/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-saved.c - saved LQL queries and their feed history */

#define G_LOG_DOMAIN "libresearch"

#include "libresearch.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <glib/gstdio.h>

/*
 * Saved queries live in one YAML file (saved.path, by default
 * $XDG_DATA_HOME/libresearch/saved.yaml), shared by libresearchd and the
 * CLI:
 *
 *   schema: libresearch.saved/1
 *   queries:
 *     - name: sabaton-lyrics
 *       query: 'search "sabaton", engines: ["genius"] | fields ...'
 *       description: new Sabaton songs on Genius
 *       created: 2026-11-03T14:05:09Z
 *       updated: 2026-11-03T14:05:09Z
 *       key: 4f0c...                      # the feed key (secret)
 *       seen:                             # feed history: guid -> first seen
 *         https://genius.com/...: 2026-11-03T14:05:09Z
 *
 * Every operation takes an exclusive flock() on "PATH.lock", reads the
 * file, changes it and writes it back atomically (a temporary file
 * renamed over it), so the daemon and the CLI can use it at the same time
 * and a crash never leaves half a file. The file is created mode 0600 in
 * a 0700 directory: the feed keys are secrets, and the queries can name
 * confidential engines.
 *
 * "seen" is what makes a saved query a monitor: every time its feed is
 * read, the guids of the rows (lrs_lql_row_guid()) not seen before are
 * recorded with the current time. A row without a published Timestamp
 * gets that time as its pubDate, so a feed reader shows when it appeared.
 * At most saved.max_seen guids are kept per query; the oldest go first,
 * but never one that is in the current result.
 */

/* ------------------------------------------------------------------------ */
/* LrsSavedQuery                                                            */
/* ------------------------------------------------------------------------ */

G_DEFINE_BOXED_TYPE(LrsSavedQuery, lrs_saved_query, lrs_saved_query_ref, lrs_saved_query_unref)

static LrsSavedQuery *
saved_query_new(void)
{
	LrsSavedQuery *self = g_new0(LrsSavedQuery, 1);

	self->ref_count = 1;
	self->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	return self;
}

/**
 * lrs_saved_query_ref:
 * @self: a saved query
 *
 * Returns: (transfer full): @self
 */
LrsSavedQuery *
lrs_saved_query_ref(
	LrsSavedQuery  *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lrs_saved_query_unref:
 * @self: (transfer full): a saved query
 */
void
lrs_saved_query_unref(
	LrsSavedQuery  *self
){
	if (self == NULL || !g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->name);
	g_free(self->query);
	g_free(self->description);
	g_free(self->key);
	g_hash_table_unref(self->seen);
	g_free(self);
}

/**
 * lrs_saved_query_key_matches:
 * @self: a saved query
 * @key: (nullable): the key a request carries
 *
 * Compares in constant time, so the answer's timing does not tell how
 * much of a guessed key was right.
 *
 * Returns: whether @key is the query's feed key
 */
gboolean
lrs_saved_query_key_matches(
	const LrsSavedQuery  *self,
	const gchar          *key
){
	gsize length;
	gsize i;
	guchar diff = 0;

	g_return_val_if_fail(self != NULL, FALSE);
	if (key == NULL || self->key == NULL)
		return FALSE;
	length = strlen(self->key);
	if (strlen(key) != length)
		return FALSE;
	for (i = 0; i < length; i++)
		diff |= (guchar)(key[i] ^ self->key[i]);
	return diff == 0;
}

/**
 * lrs_saved_name_is_valid:
 * @name: (nullable): a candidate name
 *
 * A name is 1 to %LRS_SAVED_NAME_MAX characters of a-z, 0-9, "-" and "_",
 * starting with a letter or digit: safe in a URL path and a file.
 *
 * Returns: whether @name can name a saved query
 */
gboolean
lrs_saved_name_is_valid(
	const gchar  *name
){
	const gchar *p;

	if (name == NULL || name[0] == '\0' || strlen(name) > LRS_SAVED_NAME_MAX)
		return FALSE;
	if (!g_ascii_islower(name[0]) && !g_ascii_isdigit(name[0]))
		return FALSE;
	for (p = name; *p != '\0'; p++) {
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-' && *p != '_')
			return FALSE;
	}
	return TRUE;
}

/**
 * lrs_saved_default_path:
 * @config: the configuration
 *
 * Returns: (transfer full): saved.path ("~/" expanded), or
 *   $XDG_DATA_HOME/libresearch/saved.yaml when it is empty
 */
gchar *
lrs_saved_default_path(
	LrsConfig  *config
){
	const gchar *path = lrs_config_get_string(config, "saved.path");

	if (path == NULL || path[0] == '\0')
		return g_build_filename(g_get_user_data_dir(), "libresearch", "saved.yaml", NULL);
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}

/* ------------------------------------------------------------------------ */
/* The file                                                                 */
/* ------------------------------------------------------------------------ */

/* An exclusive lock on PATH.lock; -1 with @error set on failure. The
 * directory is created (0700) on the way. */
static gint
lock_file(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *lock_path = g_strconcat(path, ".lock", NULL);
	gint fd;

	if (g_mkdir_with_parents(dir, 0700) != 0) {
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "cannot create %s: %s", dir, g_strerror(saved));
		return -1;
	}
	fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) {
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "cannot open %s: %s", lock_path, g_strerror(saved));
		return -1;
	}
	while (flock(fd, LOCK_EX) != 0) {
		gint saved = errno;

		if (saved == EINTR)
			continue;
		close(fd);
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "cannot lock %s: %s", lock_path, g_strerror(saved));
		return -1;
	}
	return fd;
}

static void
unlock_file(
	gint  fd
){
	if (fd < 0)
		return;
	flock(fd, LOCK_UN);
	close(fd);
}

/* An ISO 8601 string as microseconds (UTC); 0 when it is not one. */
static gint64
parse_time(
	const gchar  *text
){
	g_autoptr(GDateTime) dt = NULL;

	if (text == NULL)
		return 0;
	dt = g_date_time_new_from_iso8601(text, NULL);
	return dt != NULL ? g_date_time_to_unix_usec(dt) : 0;
}

/* One entry of "queries:" as an LrsSavedQuery; NULL with @error when it
 * is malformed (the file is then refused, never silently rewritten). */
static LrsSavedQuery *
query_from_json(
	JsonNode     *node,
	const gchar  *path,
	guint         index,
	GError      **error
){
	g_autoptr(LrsSavedQuery) self = NULL;
	JsonObject *object;
	const gchar *name;
	const gchar *query;
	const gchar *key;

	if (!JSON_NODE_HOLDS_OBJECT(node)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s: queries[%u] is not a mapping", path, index);
		return NULL;
	}
	object = json_node_get_object(node);
	name = json_object_get_string_member_with_default(object, "name", NULL);
	query = json_object_get_string_member_with_default(object, "query", NULL);
	key = json_object_get_string_member_with_default(object, "key", NULL);
	if (!lrs_saved_name_is_valid(name) || query == NULL || query[0] == '\0' || key == NULL || strlen(key) < 16) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE,
		            "%s: queries[%u] needs a valid name, a query and a key", path, index);
		return NULL;
	}

	self = saved_query_new();
	self->name = g_strdup(name);
	self->query = g_strdup(query);
	self->description = g_strdup(json_object_get_string_member_with_default(object, "description", NULL));
	if (self->description != NULL && self->description[0] == '\0')
		g_clear_pointer(&self->description, g_free);
	self->key = g_strdup(key);
	self->created = parse_time(json_object_get_string_member_with_default(object, "created", NULL));
	self->updated = parse_time(json_object_get_string_member_with_default(object, "updated", NULL));
	if (self->updated == 0)
		self->updated = self->created;

	/* the feed history: guid -> first seen */
	if (json_object_has_member(object, "seen") &&
	    JSON_NODE_HOLDS_OBJECT(json_object_get_member(object, "seen"))) {
		JsonObject *seen = json_object_get_object_member(object, "seen");
		g_autoptr(GList) members = json_object_get_members(seen);
		GList *l;

		for (l = members; l != NULL; l = l->next) {
			const gchar *guid = l->data;
			JsonNode *value = json_object_get_member(seen, guid);
			gint64 when = JSON_NODE_HOLDS_VALUE(value) && json_node_get_value_type(value) == G_TYPE_STRING
				? parse_time(json_node_get_string(value)) : 0;

			if (when != 0)
				g_hash_table_insert(self->seen, g_strdup(guid), g_memdup2(&when, sizeof when));
		}
	}
	return g_steal_pointer(&self);
}

/* Reads every saved query; a missing file is an empty list. */
static GPtrArray *
load(
	const gchar  *path,
	GError      **error
){
	g_autoptr(GPtrArray) queries = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_saved_query_unref);
	g_autoptr(GError) local = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *data = NULL;
	gsize length = 0;
	JsonObject *object;
	const gchar *schema;
	YamlNode *yaml;

	/* no file yet: nothing saved */
	if (!g_file_get_contents(path, &data, &length, &local)) {
		if (g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			return g_steal_pointer(&queries);
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}
	if (length == 0 || data[strspn(data, " \t\r\n")] == '\0')
		return g_steal_pointer(&queries);

	/* YAML -> JSON, and the schema */
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, data, (gssize)length, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s: %s", path, local->message);
		return NULL;
	}
	yaml = yaml_parser_get_root(parser);
	root = yaml != NULL ? yaml_node_to_json_node(yaml) : NULL;
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s: not a %s document", path, LRS_SAVED_SCHEMA);
		return NULL;
	}
	object = json_node_get_object(root);
	schema = json_object_get_string_member_with_default(object, "schema", NULL);
	if (g_strcmp0(schema, LRS_SAVED_SCHEMA) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s: schema is '%s', expected %s (refusing to rewrite it)",
		            path, schema != NULL ? schema : "(none)", LRS_SAVED_SCHEMA);
		return NULL;
	}

	/* the queries */
	if (json_object_has_member(object, "queries")) {
		JsonNode *list = json_object_get_member(object, "queries");
		JsonArray *array;
		guint i;

		if (JSON_NODE_HOLDS_NULL(list))
			return g_steal_pointer(&queries);
		if (!JSON_NODE_HOLDS_ARRAY(list)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_PARSE, "%s: queries is not a list", path);
			return NULL;
		}
		array = json_node_get_array(list);
		for (i = 0; i < json_array_get_length(array); i++) {
			LrsSavedQuery *query = query_from_json(json_array_get_element(array, i), path, i, error);

			if (query == NULL)
				return NULL;
			g_ptr_array_add(queries, query);
		}
	}
	return g_steal_pointer(&queries);
}

/* One query as the file's mapping (with the key and the history). */
static void
add_query_to_builder(
	JsonBuilder          *b,
	const LrsSavedQuery  *query
){
	g_autofree gchar *created = lql_timestamp_format_iso8601(query->created);
	g_autofree gchar *updated = lql_timestamp_format_iso8601(query->updated);
	g_autoptr(GList) guids = g_hash_table_get_keys(query->seen);
	GList *l;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, query->name);
	json_builder_set_member_name(b, "query");
	json_builder_add_string_value(b, query->query);
	if (query->description != NULL) {
		json_builder_set_member_name(b, "description");
		json_builder_add_string_value(b, query->description);
	}
	json_builder_set_member_name(b, "created");
	json_builder_add_string_value(b, created);
	json_builder_set_member_name(b, "updated");
	json_builder_add_string_value(b, updated);
	json_builder_set_member_name(b, "key");
	json_builder_add_string_value(b, query->key);

	/* sorted, so the file only changes where the history does */
	guids = g_list_sort(guids, (GCompareFunc)g_strcmp0);
	json_builder_set_member_name(b, "seen");
	json_builder_begin_object(b);
	for (l = guids; l != NULL; l = l->next) {
		const gint64 *when = g_hash_table_lookup(query->seen, l->data);
		g_autofree gchar *text = lql_timestamp_format_iso8601(*when);

		json_builder_set_member_name(b, l->data);
		json_builder_add_string_value(b, text);
	}
	json_builder_end_object(b);
	json_builder_end_object(b);
}

/* Writes every query back, atomically, mode 0600. */
static gboolean
store(
	const gchar  *path,
	GPtrArray    *queries,
	GError      **error
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "schema");
	json_builder_add_string_value(b, LRS_SAVED_SCHEMA);
	json_builder_set_member_name(b, "queries");
	json_builder_begin_array(b);
	for (i = 0; i < queries->len; i++)
		add_query_to_builder(b, g_ptr_array_index(queries, i));
	json_builder_end_array(b);
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	yaml = lrs_json_to_yaml(root);
	text = g_strconcat("# libresearch saved queries: written by libresearch; the keys are secrets.\n"
	                   "# `libresearch saved` and the /saved page change it.\n", yaml, NULL);
	return g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

static gint
find_index(
	GPtrArray    *queries,
	const gchar  *name
){
	guint i;

	for (i = 0; i < queries->len; i++) {
		LrsSavedQuery *query = g_ptr_array_index(queries, i);

		if (g_strcmp0(query->name, name) == 0)
			return (gint)i;
	}
	return -1;
}

static void
set_not_found(
	GError      **error,
	const gchar  *name
){
	g_set_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND, "no saved query named '%s'", name);
}

/* ------------------------------------------------------------------------ */
/* Operations                                                               */
/* ------------------------------------------------------------------------ */

/**
 * lrs_saved_list:
 * @path: the saved-queries file
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (element-type LrsSavedQuery) (nullable): every
 *   saved query, in the file's order (empty when there is no file)
 */
GPtrArray *
lrs_saved_list(
	const gchar  *path,
	GError      **error
){
	GPtrArray *queries;
	gint fd;

	g_return_val_if_fail(path != NULL, NULL);
	fd = lock_file(path, error);
	if (fd < 0)
		return NULL;
	queries = load(path, error);
	unlock_file(fd);
	return queries;
}

/**
 * lrs_saved_lookup:
 * @path: the saved-queries file
 * @name: the query's name
 * @error: return location for a #GError (%LRS_ERROR_NOT_FOUND)
 *
 * Returns: (transfer full) (nullable): the saved query
 */
LrsSavedQuery *
lrs_saved_lookup(
	const gchar  *path,
	const gchar  *name,
	GError      **error
){
	g_autoptr(GPtrArray) queries = NULL;
	gint index;

	g_return_val_if_fail(path != NULL && name != NULL, NULL);
	queries = lrs_saved_list(path, error);
	if (queries == NULL)
		return NULL;
	index = find_index(queries, name);
	if (index < 0) {
		set_not_found(error, name);
		return NULL;
	}
	return lrs_saved_query_ref(g_ptr_array_index(queries, index));
}

/**
 * lrs_saved_add:
 * @path: the saved-queries file
 * @name: the name (lrs_saved_name_is_valid())
 * @query: the LQL text
 * @description: (nullable): a note
 * @replace: replace a query of the same name (keeping its feed key and
 *   history) instead of refusing
 * @max_queries: the most saved queries the file may hold; 0: no limit
 * @error: return location for a #GError
 *
 * Saves a query. A new query gets a fresh random feed key. The text is
 * stored as given: whether it runs is checked by the caller (the CLI and
 * the web routes prepare it first).
 *
 * Returns: (transfer full) (nullable): the saved query
 */
LrsSavedQuery *
lrs_saved_add(
	const gchar  *path,
	const gchar  *name,
	const gchar  *query,
	const gchar  *description,
	gboolean      replace,
	guint         max_queries,
	GError      **error
){
	g_autoptr(GPtrArray) queries = NULL;
	LrsSavedQuery *entry;
	gint64 now = g_get_real_time();
	gint index;
	gint fd;

	g_return_val_if_fail(path != NULL, NULL);
	if (!lrs_saved_name_is_valid(name)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "'%s' is not a valid name: 1 to %d of a-z, 0-9, '-' and '_', starting with a letter or digit",
		            name != NULL ? name : "", LRS_SAVED_NAME_MAX);
		return NULL;
	}
	if (query == NULL || query[strspn(query, " \t\r\n")] == '\0') {
		g_set_error_literal(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "the query is empty");
		return NULL;
	}

	fd = lock_file(path, error);
	if (fd < 0)
		return NULL;
	queries = load(path, error);
	if (queries == NULL) {
		unlock_file(fd);
		return NULL;
	}

	index = find_index(queries, name);
	if (index >= 0 && !replace) {
		unlock_file(fd);
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "a saved query named '%s' already exists (replace it to change it)", name);
		return NULL;
	}
	if (index < 0 && max_queries > 0 && queries->len >= max_queries) {
		unlock_file(fd);
		g_set_error(error, LRS_ERROR, LRS_ERROR_TOO_LARGE,
		            "%u queries are saved already (saved.max_queries); remove one first", queries->len);
		return NULL;
	}

	if (index >= 0) {
		/* a replacement keeps the key and the history (and its place) */
		entry = g_ptr_array_index(queries, index);
		if (g_strcmp0(entry->query, query) != 0)
			g_hash_table_remove_all(entry->seen);   /* another query: its rows start fresh */
		g_free(entry->query);
		entry->query = g_strdup(query);
		g_free(entry->description);
		entry->description = description != NULL && description[0] != '\0' ? g_strdup(description) : NULL;
		entry->updated = now;
	} else {
		/* a fresh feed key: 128 bits from the kernel's CSPRNG */
		entry = saved_query_new();
		entry->name = g_strdup(name);
		entry->query = g_strdup(query);
		entry->description = description != NULL && description[0] != '\0' ? g_strdup(description) : NULL;
		entry->key = lrs_random_token(16);
		entry->created = now;
		entry->updated = now;
		g_ptr_array_add(queries, entry);
	}

	if (!store(path, queries, error)) {
		unlock_file(fd);
		return NULL;
	}
	unlock_file(fd);
	return lrs_saved_query_ref(entry);
}

/**
 * lrs_saved_remove:
 * @path: the saved-queries file
 * @name: the query's name
 * @error: return location for a #GError (%LRS_ERROR_NOT_FOUND)
 *
 * Removes a saved query with its feed key and history.
 *
 * Returns: %TRUE when it was removed
 */
gboolean
lrs_saved_remove(
	const gchar  *path,
	const gchar  *name,
	GError      **error
){
	g_autoptr(GPtrArray) queries = NULL;
	gboolean ok;
	gint index;
	gint fd;

	g_return_val_if_fail(path != NULL && name != NULL, FALSE);
	fd = lock_file(path, error);
	if (fd < 0)
		return FALSE;
	queries = load(path, error);
	if (queries == NULL) {
		unlock_file(fd);
		return FALSE;
	}
	index = find_index(queries, name);
	if (index < 0) {
		unlock_file(fd);
		set_not_found(error, name);
		return FALSE;
	}
	g_ptr_array_remove_index(queries, (guint)index);
	ok = store(path, queries, error);
	unlock_file(fd);
	return ok;
}

/* Sorts guids by first-seen time, oldest first. */
static gint
compare_seen(
	gconstpointer  a,
	gconstpointer  b,
	gpointer       user_data
){
	GHashTable *seen = user_data;
	const gint64 *ta = g_hash_table_lookup(seen, *(const gchar * const *)a);
	const gint64 *tb = g_hash_table_lookup(seen, *(const gchar * const *)b);

	if (*ta != *tb)
		return *ta < *tb ? -1 : 1;
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lrs_saved_record:
 * @path: the saved-queries file
 * @name: the query's name
 * @result: a result of running the query
 * @max_seen: the most guids kept in the history; 0: no limit
 * @error: return location for a #GError
 *
 * Records the rows of @result in the query's history: every guid
 * (lrs_lql_row_guid()) not seen before gets the current time. When the
 * history grows past @max_seen, the oldest guids that are not in @result
 * are forgotten. The file is written only when something changed.
 *
 * Returns: (transfer full) (nullable): the saved query with its history
 */
LrsSavedQuery *
lrs_saved_record(
	const gchar         *path,
	const gchar         *name,
	const LrsLqlResult  *result,
	guint                max_seen,
	GError             **error
){
	g_autoptr(GPtrArray) queries = NULL;
	g_autoptr(GHashTable) current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	LrsSavedQuery *entry;
	gint64 now = g_get_real_time();
	gboolean changed = FALSE;
	gint index;
	gint fd;
	guint i;

	g_return_val_if_fail(path != NULL && name != NULL && result != NULL, NULL);
	fd = lock_file(path, error);
	if (fd < 0)
		return NULL;
	queries = load(path, error);
	if (queries == NULL) {
		unlock_file(fd);
		return NULL;
	}
	index = find_index(queries, name);
	if (index < 0) {
		unlock_file(fd);
		set_not_found(error, name);
		return NULL;
	}
	entry = g_ptr_array_index(queries, index);

	/* the rows not seen before get the current time */
	for (i = 0; result->table != NULL && result->explain == NULL && i < lql_table_get_n_rows(result->table); i++) {
		gchar *guid = lrs_lql_row_guid(result->table, lql_table_get_row(result->table, i));

		if (!g_hash_table_contains(entry->seen, guid)) {
			g_hash_table_insert(entry->seen, g_strdup(guid), g_memdup2(&now, sizeof now));
			changed = TRUE;
		}
		g_hash_table_add(current, guid);
	}

	/* over the limit: the oldest that are gone from the result go first */
	if (max_seen > 0 && g_hash_table_size(entry->seen) > max_seen) {
		g_autoptr(GPtrArray) guids = g_ptr_array_new();
		GHashTableIter iter;
		gpointer key;
		guint excess = g_hash_table_size(entry->seen) - max_seen;

		g_hash_table_iter_init(&iter, entry->seen);
		while (g_hash_table_iter_next(&iter, &key, NULL)) {
			if (!g_hash_table_contains(current, key))
				g_ptr_array_add(guids, key);
		}
		g_ptr_array_sort_with_data(guids, compare_seen, entry->seen);
		for (i = 0; i < guids->len && excess > 0; i++, excess--) {
			g_hash_table_remove(entry->seen, g_ptr_array_index(guids, i));
			changed = TRUE;
		}
	}

	if (changed && !store(path, queries, error)) {
		unlock_file(fd);
		return NULL;
	}
	unlock_file(fd);
	return lrs_saved_query_ref(entry);
}

/**
 * lrs_saved_feed:
 * @self: a saved query (with its history, from lrs_saved_record())
 * @result: a result of running it
 * @link: (nullable): the channel's link
 *
 * Returns: (transfer full): @result as the query's RSS feed: the channel
 *   is named after the query, and rows without a published Timestamp
 *   carry the time they were first seen
 */
gchar *
lrs_saved_feed(
	const LrsSavedQuery  *self,
	const LrsLqlResult   *result,
	const gchar          *link
){
	g_autofree gchar *title = NULL;

	g_return_val_if_fail(self != NULL && result != NULL, NULL);
	title = g_strdup_printf("libresearch: %s", self->name);
	return lrs_lql_result_to_rss(result, title, link,
	                             self->description != NULL ? self->description : self->query, self->seen);
}

/**
 * lrs_saved_query_to_json:
 * @self: a saved query
 * @feed_url: (nullable): its feed's URL (with the key), when known
 *
 * The machine form used by /api/v1/saved and `libresearch saved --json`:
 * {name, query, description, created, updated, seen, feed_url}, where
 * seen is the number of rows in the history. The key itself is only in
 * @feed_url.
 *
 * Returns: (transfer full): the JSON object
 */
JsonNode *
lrs_saved_query_to_json(
	const LrsSavedQuery  *self,
	const gchar          *feed_url
){
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autofree gchar *created = NULL;
	g_autofree gchar *updated = NULL;

	g_return_val_if_fail(self != NULL, NULL);
	created = lql_timestamp_format_iso8601(self->created);
	updated = lql_timestamp_format_iso8601(self->updated);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "name");
	json_builder_add_string_value(b, self->name);
	json_builder_set_member_name(b, "query");
	json_builder_add_string_value(b, self->query);
	json_builder_set_member_name(b, "description");
	if (self->description != NULL)
		json_builder_add_string_value(b, self->description);
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "created");
	json_builder_add_string_value(b, created);
	json_builder_set_member_name(b, "updated");
	json_builder_add_string_value(b, updated);
	json_builder_set_member_name(b, "seen");
	json_builder_add_int_value(b, g_hash_table_size(self->seen));
	json_builder_set_member_name(b, "feed_url");
	if (feed_url != NULL)
		json_builder_add_string_value(b, feed_url);
	else
		json_builder_add_null_value(b);
	json_builder_end_object(b);
	return json_builder_get_root(b);
}
