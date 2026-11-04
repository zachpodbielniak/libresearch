/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* index-store.c - the personal index: SQLite FTS5 over saved documents */

#include "index-store.h"

#include <glib/gstdio.h>
#include <sqlite3.h>
#include <string.h>

/*
 * One SQLite database (WAL, so the daemon and the CLI can share it) with
 * a "documents" table and an external-content FTS5 table over its title,
 * description and body, kept in step by triggers.
 *
 * Every document has a source and a URI. Web pages are source "web" with
 * their URL; the schema is ready for other sources (org notes would be
 * "org" with a file:// URI and an optional #heading) without a migration.
 *
 * Searches rank with bm25, title weighted over description over body,
 * and take snippets from the best-matching column. The query is never
 * passed to FTS5 as syntax: it is split into folded words, each quoted,
 * so a stray quote, colon or NEAR in a query cannot break or widen it.
 */

#define SCHEMA_VERSION (1)

/* database failures: the index is part of a module */
#define STORE_ERROR (LRS_ERROR_MODULE)

/* the most words of a query used in the match */
#define MAX_QUERY_WORDS (16)

struct _LrsIndexStore
{
	GObject   parent_instance;
	sqlite3  *db;
	gchar    *path;
};

G_DEFINE_FINAL_TYPE(LrsIndexStore, lrs_index_store, G_TYPE_OBJECT)

static const gchar schema_sql[] =
	"CREATE TABLE IF NOT EXISTS documents ("
	"  id INTEGER PRIMARY KEY,"
	"  source TEXT NOT NULL DEFAULT 'web',"
	"  uri TEXT NOT NULL UNIQUE,"
	"  title TEXT NOT NULL DEFAULT '',"
	"  description TEXT NOT NULL DEFAULT '',"
	"  body TEXT NOT NULL DEFAULT '',"
	"  origin TEXT NOT NULL DEFAULT 'auto',"
	"  saved_at INTEGER NOT NULL,"
	"  updated_at INTEGER NOT NULL);"
	"CREATE INDEX IF NOT EXISTS documents_updated ON documents(origin, updated_at);"
	"CREATE VIRTUAL TABLE IF NOT EXISTS documents_fts USING fts5("
	"  title, description, body, content='documents', content_rowid='id',"
	"  tokenize='porter unicode61 remove_diacritics 2');"
	"CREATE TRIGGER IF NOT EXISTS documents_ai AFTER INSERT ON documents BEGIN"
	"  INSERT INTO documents_fts(rowid, title, description, body)"
	"  VALUES (new.id, new.title, new.description, new.body); END;"
	"CREATE TRIGGER IF NOT EXISTS documents_ad AFTER DELETE ON documents BEGIN"
	"  INSERT INTO documents_fts(documents_fts, rowid, title, description, body)"
	"  VALUES ('delete', old.id, old.title, old.description, old.body); END;"
	"CREATE TRIGGER IF NOT EXISTS documents_au AFTER UPDATE ON documents BEGIN"
	"  INSERT INTO documents_fts(documents_fts, rowid, title, description, body)"
	"  VALUES ('delete', old.id, old.title, old.description, old.body);"
	"  INSERT INTO documents_fts(rowid, title, description, body)"
	"  VALUES (new.id, new.title, new.description, new.body); END;";

static void
lrs_index_store_finalize(GObject *object)
{
	LrsIndexStore *self = LRS_INDEX_STORE(object);

	if (self->db != NULL)
		sqlite3_close_v2(self->db);
	g_free(self->path);
	G_OBJECT_CLASS(lrs_index_store_parent_class)->finalize(object);
}

static void
lrs_index_store_class_init(LrsIndexStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_index_store_finalize;
}

static void
lrs_index_store_init(LrsIndexStore *self)
{
	(void)self;
}

/* Sets @error from the database's last error, prefixed with @what. */
static void
set_db_error(
	LrsIndexStore  *self,
	const gchar    *what,
	GError        **error
){
	g_set_error(error, LRS_ERROR, STORE_ERROR, "personal index %s: %s", what, sqlite3_errmsg(self->db));
}

/* Runs SQL without results. */
static gboolean
exec(
	LrsIndexStore  *self,
	const gchar    *sql,
	GError        **error
){
	gchar *message = NULL;

	if (sqlite3_exec(self->db, sql, NULL, NULL, &message) != SQLITE_OK) {
		g_set_error(error, LRS_ERROR, STORE_ERROR, "personal index: %s",
		            message != NULL ? message : sqlite3_errmsg(self->db));
		sqlite3_free(message);
		return FALSE;
	}
	return TRUE;
}

/* Prepares @sql, or FALSE with an error. */
static gboolean
prepare(
	LrsIndexStore   *self,
	const gchar     *sql,
	sqlite3_stmt   **out,
	GError         **error
){
	if (sqlite3_prepare_v2(self->db, sql, -1, out, NULL) != SQLITE_OK) {
		set_db_error(self, "query", error);
		return FALSE;
	}
	return TRUE;
}

/* A text column as a new string ("" for NULL). */
static gchar *
column_text(
	sqlite3_stmt  *stmt,
	gint           column
){
	const guchar *text = sqlite3_column_text(stmt, column);

	return g_strdup(text != NULL ? (const gchar *)text : "");
}

/**
 * lrs_index_store_open:
 * @path: the database file; created (mode 0600, directory 0700) when
 *   missing
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the store
 */
LrsIndexStore *
lrs_index_store_open(
	const gchar  *path,
	GError      **error
){
	g_autoptr(LrsIndexStore) self = g_object_new(LRS_INDEX_TYPE_STORE, NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);
	gchar version_sql[64];
	sqlite3_stmt *stmt = NULL;
	gint version = 0;

	self->path = g_strdup(path);
	if (g_mkdir_with_parents(dir, 0700) != 0) {
		g_set_error(error, LRS_ERROR, STORE_ERROR, "personal index: cannot create %s", dir);
		return NULL;
	}
	if (sqlite3_open_v2(path, &self->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
	                    NULL) != SQLITE_OK) {
		set_db_error(self, "open", error);
		return NULL;
	}
	/* browsing history: readable by its owner only (WAL files inherit it) */
	if (g_chmod(path, 0600) != 0) {
		g_set_error(error, LRS_ERROR, STORE_ERROR, "personal index: cannot chmod %s", path);
		return NULL;
	}
	sqlite3_busy_timeout(self->db, 3000);
	if (!exec(self, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", error))
		return NULL;

	/* schema: created on first use; a newer one is refused, not guessed at */
	if (!prepare(self, "PRAGMA user_version", &stmt, error))
		return NULL;
	if (sqlite3_step(stmt) == SQLITE_ROW)
		version = sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);
	if (version > SCHEMA_VERSION) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "personal index %s has schema %d, newer than this libresearch (%d)",
		            path, version, SCHEMA_VERSION);
		return NULL;
	}
	if (!exec(self, schema_sql, error))
		return NULL;
	g_snprintf(version_sql, sizeof version_sql, "PRAGMA user_version=%d", SCHEMA_VERSION);
	if (!exec(self, version_sql, error))
		return NULL;
	return g_steal_pointer(&self);
}

/**
 * lrs_index_store_get_path:
 * @self: a #LrsIndexStore
 *
 * Returns: (transfer none): the database file
 */
const gchar *
lrs_index_store_get_path(
	LrsIndexStore  *self
){
	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), NULL);
	return self->path;
}

/**
 * lrs_index_store_put:
 * @self: a #LrsIndexStore
 * @source: the kind of document, "web" for pages
 * @uri: its address; the key (saving it again updates it)
 * @title: (nullable): title
 * @description: (nullable): description or summary
 * @body: (nullable): the readable text
 * @origin: why it is saved; a document saved on purpose stays so
 * @error: return location for a #GError
 *
 * Returns: %TRUE when stored
 */
gboolean
lrs_index_store_put(
	LrsIndexStore   *self,
	const gchar     *source,
	const gchar     *uri,
	const gchar     *title,
	const gchar     *description,
	const gchar     *body,
	LrsIndexOrigin   origin,
	GError         **error
){
	static const gchar sql[] =
		"INSERT INTO documents (source, uri, title, description, body, origin, saved_at, updated_at)"
		" VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?7)"
		" ON CONFLICT(uri) DO UPDATE SET source = excluded.source, title = excluded.title,"
		" description = excluded.description, body = excluded.body, updated_at = excluded.updated_at,"
		" origin = CASE WHEN documents.origin = 'save' THEN 'save' ELSE excluded.origin END";
	sqlite3_stmt *stmt = NULL;
	gint rc;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), FALSE);
	g_return_val_if_fail(uri != NULL && source != NULL, FALSE);

	if (!prepare(self, sql, &stmt, error))
		return FALSE;
	sqlite3_bind_text(stmt, 1, source, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, uri, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, title != NULL ? title : "", -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 4, description != NULL ? description : "", -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 5, body != NULL ? body : "", -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 6, origin == LRS_INDEX_ORIGIN_SAVE ? "save" : "auto", -1, SQLITE_STATIC);
	sqlite3_bind_int64(stmt, 7, g_get_real_time() / G_USEC_PER_SEC);
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_DONE) {
		set_db_error(self, "save", error);
		return FALSE;
	}
	return TRUE;
}

/**
 * lrs_index_store_has:
 * @self: a #LrsIndexStore
 * @uri: an address
 *
 * Returns: %TRUE when @uri is in the index
 */
gboolean
lrs_index_store_has(
	LrsIndexStore  *self,
	const gchar    *uri
){
	sqlite3_stmt *stmt = NULL;
	gboolean found;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), FALSE);
	if (uri == NULL || sqlite3_prepare_v2(self->db, "SELECT 1 FROM documents WHERE uri = ?1", -1, &stmt,
	                                      NULL) != SQLITE_OK)
		return FALSE;
	sqlite3_bind_text(stmt, 1, uri, -1, SQLITE_TRANSIENT);
	found = sqlite3_step(stmt) == SQLITE_ROW;
	sqlite3_finalize(stmt);
	return found;
}

/**
 * lrs_index_store_get:
 * @self: the store
 * @uri: a page's URL
 * @max_age_seconds: the oldest copy accepted, by its last update; 0 for
 *   any age
 *
 * One indexed page by its URL, as an #LrsExtractResult (url, title,
 * description, text), so a page read before need not be fetched again.
 *
 * Returns: (transfer full) (nullable): the page, %NULL when it is not
 *   indexed, has no text, or is older than @max_age_seconds
 */
LrsExtractResult *
lrs_index_store_get(
	LrsIndexStore  *self,
	const gchar    *uri,
	gint64          max_age_seconds
){
	sqlite3_stmt *stmt = NULL;
	LrsExtractResult *page = NULL;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), NULL);
	if (uri == NULL || sqlite3_prepare_v2(self->db,
	                                      "SELECT title, description, body FROM documents"
	                                      " WHERE uri = ?1 AND body <> '' AND (?2 = 0 OR updated_at >= ?3)",
	                                      -1, &stmt, NULL) != SQLITE_OK)
		return NULL;
	sqlite3_bind_text(stmt, 1, uri, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 2, max_age_seconds);
	sqlite3_bind_int64(stmt, 3, g_get_real_time() / G_USEC_PER_SEC - max_age_seconds);
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		/* the same shape a fetch gives, minus what the index does not keep */
		page = lrs_extract_result_new(uri);
		page->title = g_strdup((const gchar *)sqlite3_column_text(stmt, 0));
		page->description = g_strdup((const gchar *)sqlite3_column_text(stmt, 1));
		page->text = g_strdup((const gchar *)sqlite3_column_text(stmt, 2));
		page->length = g_utf8_strlen(page->text, -1);
	}
	sqlite3_finalize(stmt);
	return page;
}

/**
 * lrs_index_store_match_query:
 * @text: a search query as typed
 *
 * The FTS5 MATCH expression for @text: every word (folded, at most
 * 16) quoted, all required. Quotes inside a word are doubled, so the
 * expression never carries FTS5 syntax from the query.
 *
 * Returns: (transfer full) (nullable): the expression, %NULL when @text
 *   has no words
 */
gchar *
lrs_index_store_match_query(
	const gchar  *text
){
	g_auto(GStrv) words = NULL;
	GString *out;
	guint used = 0;
	guint i;

	if (text == NULL)
		return NULL;
	words = g_str_tokenize_and_fold(text, NULL, NULL);
	out = g_string_new(NULL);
	for (i = 0; words[i] != NULL && used < MAX_QUERY_WORDS; i++) {
		g_auto(GStrv) parts = NULL;

		if (words[i][0] == '\0')
			continue;
		parts = g_strsplit(words[i], "\"", -1);
		{
			g_autofree gchar *escaped = g_strjoinv("\"\"", parts);

			g_string_append_printf(out, "%s\"%s\"", used > 0 ? " " : "", escaped);
		}
		used++;
	}
	if (used == 0) {
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

/**
 * lrs_index_store_search:
 * @self: a #LrsIndexStore
 * @text: the query as typed
 * @limit: the most results
 * @offset: results to skip (paging)
 * @error: return location for a #GError
 *
 * Returns: (transfer container) (element-type LrsResult) (nullable): the
 *   matching documents, best first, each with a snippet and the
 *   document's source and date as extra.indexed / extra.source
 */
GPtrArray *
lrs_index_store_search(
	LrsIndexStore  *self,
	const gchar    *text,
	guint           limit,
	guint           offset,
	GError        **error
){
	static const gchar sql[] =
		"SELECT d.uri, d.title, snippet(documents_fts, -1, '', '', '\xe2\x80\xa6', 32), d.source,"
		" d.updated_at, d.origin"
		" FROM documents_fts JOIN documents d ON d.id = documents_fts.rowid"
		" WHERE documents_fts MATCH ?1"
		" ORDER BY bm25(documents_fts, 10.0, 4.0, 1.0) LIMIT ?2 OFFSET ?3";
	g_autoptr(GPtrArray) results = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	g_autofree gchar *match = lrs_index_store_match_query(text);
	sqlite3_stmt *stmt = NULL;
	gint rc;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), NULL);
	if (match == NULL)
		return g_steal_pointer(&results);
	if (!prepare(self, sql, &stmt, error))
		return NULL;
	sqlite3_bind_text(stmt, 1, match, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 2, (gint)limit);
	sqlite3_bind_int(stmt, 3, (gint)offset);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		g_autofree gchar *uri = column_text(stmt, 0);
		g_autofree gchar *title = column_text(stmt, 1);
		g_autofree gchar *snippet = column_text(stmt, 2);
		g_autofree gchar *source = column_text(stmt, 3);
		g_autofree gchar *origin = column_text(stmt, 5);
		g_autoptr(GDateTime) when = g_date_time_new_from_unix_utc(sqlite3_column_int64(stmt, 4));
		g_autofree gchar *date = when != NULL ? g_date_time_format(when, "%Y-%m-%d") : NULL;
		LrsResult *r = lrs_result_new(uri, title[0] != '\0' ? title : uri,
		                              snippet[0] != '\0' ? snippet : NULL);

		if (date != NULL)
			lrs_result_set_extra(r, "indexed", date);
		if (g_strcmp0(origin, "save") == 0)
			lrs_result_set_extra(r, "saved", "yes");
		if (g_strcmp0(source, "web") != 0)
			lrs_result_set_extra(r, "source", source);
		g_ptr_array_add(results, r);
	}
	sqlite3_finalize(stmt);
	if (rc != SQLITE_DONE) {
		set_db_error(self, "search", error);
		return NULL;
	}
	return g_steal_pointer(&results);
}

/* Runs a DELETE with one optional text parameter; the rows removed or -1. */
static gint
delete_where(
	LrsIndexStore  *self,
	const gchar    *sql,
	const gchar    *param,
	GError        **error
){
	sqlite3_stmt *stmt = NULL;
	gint rc;

	if (!prepare(self, sql, &stmt, error))
		return -1;
	if (param != NULL)
		sqlite3_bind_text(stmt, 1, param, -1, SQLITE_TRANSIENT);
	rc = sqlite3_step(stmt);
	sqlite3_finalize(stmt);
	if (rc != SQLITE_DONE) {
		set_db_error(self, "delete", error);
		return -1;
	}
	return sqlite3_changes(self->db);
}

/**
 * lrs_index_store_forget:
 * @self: a #LrsIndexStore
 * @target: a URI (that document), or a host name such as "example.org"
 *   (every page on it and its subdomains)
 * @error: return location for a #GError
 *
 * Returns: the documents removed, or -1 with @error set
 */
gint
lrs_index_store_forget(
	LrsIndexStore  *self,
	const gchar    *target,
	GError        **error
){
	g_autofree gchar *host = NULL;
	g_autoptr(GArray) ids = NULL;
	sqlite3_stmt *stmt = NULL;
	gint removed = 0;
	guint i;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), -1);
	g_return_val_if_fail(target != NULL, -1);

	if (strstr(target, "://") != NULL)
		return delete_where(self, "DELETE FROM documents WHERE uri = ?1", target, error);

	/* a host: compare parsed hosts in C, so a path that merely contains
	 * the name never matches */
	host = g_ascii_strdown(target, -1);
	if (host[0] == '\0' || strpbrk(host, "/:?#@ ") != NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "'%s' is neither a URL nor a host name", target);
		return -1;
	}
	if (!prepare(self, "SELECT id, uri FROM documents WHERE source = 'web'", &stmt, error))
		return -1;
	ids = g_array_new(FALSE, FALSE, sizeof(gint64));
	while (sqlite3_step(stmt) == SQLITE_ROW) {
		g_autofree gchar *uri = column_text(stmt, 1);
		g_autofree gchar *raw = lrs_url_get_host(uri);
		g_autofree gchar *doc_host = raw != NULL ? g_ascii_strdown(raw, -1) : NULL;
		gint64 id = sqlite3_column_int64(stmt, 0);

		if (doc_host == NULL)
			continue;
		if (g_strcmp0(doc_host, host) == 0 ||
		    (g_str_has_suffix(doc_host, host) && strlen(doc_host) > strlen(host) &&
		     doc_host[strlen(doc_host) - strlen(host) - 1] == '.'))
			g_array_append_val(ids, id);
	}
	sqlite3_finalize(stmt);
	if (!prepare(self, "DELETE FROM documents WHERE id = ?1", &stmt, error))
		return -1;
	for (i = 0; i < ids->len; i++) {
		sqlite3_bind_int64(stmt, 1, g_array_index(ids, gint64, i));
		if (sqlite3_step(stmt) != SQLITE_DONE) {
			sqlite3_finalize(stmt);
			set_db_error(self, "delete", error);
			return -1;
		}
		removed += sqlite3_changes(self->db);
		sqlite3_reset(stmt);
	}
	sqlite3_finalize(stmt);
	return removed;
}

/**
 * lrs_index_store_purge:
 * @self: a #LrsIndexStore
 * @error: return location for a #GError
 *
 * Removes every document and compacts the file.
 *
 * Returns: the documents removed, or -1 with @error set
 */
gint
lrs_index_store_purge(
	LrsIndexStore  *self,
	GError        **error
){
	gint removed;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), -1);
	removed = delete_where(self, "DELETE FROM documents", NULL, error);
	if (removed < 0)
		return -1;
	/* the text must not linger in free pages or the WAL */
	if (!exec(self, "INSERT INTO documents_fts(documents_fts) VALUES('rebuild'); VACUUM;"
	                " PRAGMA wal_checkpoint(TRUNCATE);", error))
		return -1;
	return removed;
}

/**
 * lrs_index_store_prune:
 * @self: a #LrsIndexStore
 * @max_age_seconds: automatically saved documents not updated for longer
 *   are removed; 0 keeps them forever
 * @max_documents: the most automatically saved documents kept (the
 *   oldest go first); 0 for no limit
 * @error: return location for a #GError
 *
 * Documents saved on purpose are never pruned.
 *
 * Returns: the documents removed, or -1 with @error set
 */
gint
lrs_index_store_prune(
	LrsIndexStore  *self,
	gint64          max_age_seconds,
	gint64          max_documents,
	GError        **error
){
	sqlite3_stmt *stmt = NULL;
	gint removed = 0;
	gint rc;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), -1);
	if (max_age_seconds > 0) {
		if (!prepare(self, "DELETE FROM documents WHERE origin = 'auto' AND updated_at < ?1", &stmt, error))
			return -1;
		sqlite3_bind_int64(stmt, 1, g_get_real_time() / G_USEC_PER_SEC - max_age_seconds);
		rc = sqlite3_step(stmt);
		sqlite3_finalize(stmt);
		if (rc != SQLITE_DONE) {
			set_db_error(self, "prune", error);
			return -1;
		}
		removed += sqlite3_changes(self->db);
	}
	if (max_documents > 0) {
		if (!prepare(self, "DELETE FROM documents WHERE id IN (SELECT id FROM documents WHERE origin = 'auto'"
		                   " ORDER BY updated_at DESC, id DESC LIMIT -1 OFFSET ?1)", &stmt, error))
			return -1;
		sqlite3_bind_int64(stmt, 1, max_documents);
		rc = sqlite3_step(stmt);
		sqlite3_finalize(stmt);
		if (rc != SQLITE_DONE) {
			set_db_error(self, "prune", error);
			return -1;
		}
		removed += sqlite3_changes(self->db);
	}
	return removed;
}

/**
 * lrs_index_store_count:
 * @self: a #LrsIndexStore
 * @out_saved: (out) (optional): how many were saved on purpose
 *
 * Returns: the documents in the index
 */
gint64
lrs_index_store_count(
	LrsIndexStore   *self,
	gint64          *out_saved
){
	sqlite3_stmt *stmt = NULL;
	gint64 total = 0;

	g_return_val_if_fail(LRS_INDEX_IS_STORE(self), 0);
	if (out_saved != NULL)
		*out_saved = 0;
	if (sqlite3_prepare_v2(self->db, "SELECT count(*), coalesce(sum(origin = 'save'), 0) FROM documents", -1,
	                       &stmt, NULL) != SQLITE_OK)
		return 0;
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		total = sqlite3_column_int64(stmt, 0);
		if (out_saved != NULL)
			*out_saved = sqlite3_column_int64(stmt, 1);
	}
	sqlite3_finalize(stmt);
	return total;
}
