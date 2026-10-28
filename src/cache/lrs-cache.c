/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-cache.c - two-level (memory LRU + disk) response cache */

#include "lrs-error.h"
#include "cache/lrs-cache.h"

#include <glib/gstdio.h>
#include <errno.h>
#include <string.h>

/*
 * On-disk entry layout: a one-line header "LRS1 <content-type>\n" followed
 * by the raw body. Entries live at <dir>/<namespace>/<hh>/<sha256>, where
 * <hh> is the first two hex digits, so no directory grows unbounded.
 * Freshness is the file's mtime: an entry older than the caller's TTL is a
 * miss (and is removed). Writes go through g_file_set_contents(), which
 * writes a temporary file and renames it, so readers never see a partial
 * entry.
 */

#define DISK_MAGIC "LRS1 "

typedef struct
{
	gchar   *hash;
	GBytes  *data;
	gchar   *content_type;
	gint64   stored_at;   /* real time, seconds */
	GList   *link;        /* node in the LRU queue, data == this entry */
} MemEntry;

struct _LrsCache
{
	GObject      parent_instance;

	gchar       *directory;      /* NULL: memory only */
	guint        memory_entries;
	guint64      max_disk_bytes;
	GMutex       lock;
	GHashTable  *entries;        /* hash -> MemEntry */
	GQueue       lru;            /* head = most recently used */
};

G_DEFINE_FINAL_TYPE(LrsCache, lrs_cache, G_TYPE_OBJECT)

static void
mem_entry_free(
	gpointer  data
){
	MemEntry *entry = data;

	g_free(entry->hash);
	g_bytes_unref(entry->data);
	g_free(entry->content_type);
	g_free(entry);
}

static void
lrs_cache_finalize(GObject *object)
{
	LrsCache *self = LRS_CACHE(object);

	g_queue_clear(&self->lru);
	g_hash_table_unref(self->entries);
	g_free(self->directory);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(lrs_cache_parent_class)->finalize(object);
}

static void
lrs_cache_class_init(LrsCacheClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_cache_finalize;
}

static void
lrs_cache_init(LrsCache *self)
{
	g_mutex_init(&self->lock);
	self->entries = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, mem_entry_free);
	g_queue_init(&self->lru);
}

/**
 * lrs_cache_new:
 * @directory: (nullable): on-disk root, or %NULL for a memory-only cache
 * @memory_entries: entries kept in memory (0 disables the memory level)
 * @max_disk_bytes: disk budget enforced by lrs_cache_sweep(), 0 = unlimited
 *
 * Returns: (transfer full): a new #LrsCache
 */
LrsCache *
lrs_cache_new(
	const gchar  *directory,
	guint         memory_entries,
	guint64       max_disk_bytes
){
	LrsCache *self;

	self = g_object_new(LRS_TYPE_CACHE, NULL);
	self->directory = g_strdup(directory);
	self->memory_entries = memory_entries;
	self->max_disk_bytes = max_disk_bytes;
	return self;
}

/**
 * lrs_cache_get_directory:
 * @self: a #LrsCache
 *
 * Returns: (transfer none) (nullable): the disk root
 */
const gchar *
lrs_cache_get_directory(
	LrsCache  *self
){
	g_return_val_if_fail(LRS_IS_CACHE(self), NULL);
	return self->directory;
}

/**
 * lrs_cache_hash_key:
 * @namespace_: entry namespace, e.g. "engine"
 * @key: the entry key, e.g. a request URL
 *
 * Returns: (transfer full): the SHA-256 hex digest naming the entry
 */
gchar *
lrs_cache_hash_key(
	const gchar  *namespace_,
	const gchar  *key
){
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);

	g_checksum_update(sum, (const guchar *)namespace_, (gssize)strlen(namespace_));
	g_checksum_update(sum, (const guchar *)"\n", 1);
	g_checksum_update(sum, (const guchar *)key, (gssize)strlen(key));
	return g_strdup(g_checksum_get_string(sum));
}

/* Namespaces become directory names, so only a safe charset is allowed. */
static gboolean
namespace_is_valid(
	const gchar  *ns
){
	const gchar *p;

	if (ns == NULL || ns[0] == '\0' || strlen(ns) > 32)
		return FALSE;
	for (p = ns; *p != '\0'; p++) {
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			return FALSE;
	}
	return TRUE;
}

static gchar *
entry_path(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *hash
){
	gchar shard[3];

	shard[0] = hash[0];
	shard[1] = hash[1];
	shard[2] = '\0';
	return g_build_filename(self->directory, namespace_, shard, hash, NULL);
}

/* Moves a memory entry to the head of the LRU queue. Lock held. */
static void
touch_locked(
	LrsCache  *self,
	MemEntry  *entry
){
	g_queue_unlink(&self->lru, entry->link);
	g_queue_push_head_link(&self->lru, entry->link);
}

/* Inserts or replaces a memory entry, evicting from the tail. Lock held. */
static void
remember_locked(
	LrsCache     *self,
	const gchar  *hash,
	GBytes       *data,
	const gchar  *content_type,
	gint64        stored_at
){
	MemEntry *entry;

	if (self->memory_entries == 0)
		return;

	entry = g_hash_table_lookup(self->entries, hash);
	if (entry != NULL) {
		g_queue_delete_link(&self->lru, entry->link);
		g_hash_table_remove(self->entries, hash);
	}
	entry = g_new0(MemEntry, 1);
	entry->hash = g_strdup(hash);
	entry->data = g_bytes_ref(data);
	entry->content_type = g_strdup(content_type);
	entry->stored_at = stored_at;
	g_queue_push_head(&self->lru, entry);
	entry->link = self->lru.head;
	g_hash_table_insert(self->entries, entry->hash, entry);

	while (self->lru.length > self->memory_entries) {
		MemEntry *victim = g_queue_pop_tail(&self->lru);

		g_hash_table_remove(self->entries, victim->hash);
	}
}

static void
forget_locked(
	LrsCache     *self,
	const gchar  *hash
){
	MemEntry *entry = g_hash_table_lookup(self->entries, hash);

	if (entry == NULL)
		return;
	g_queue_delete_link(&self->lru, entry->link);
	g_hash_table_remove(self->entries, hash);
}

/**
 * lrs_cache_lookup:
 * @self: a #LrsCache
 * @namespace_: entry namespace
 * @key: entry key
 * @ttl_seconds: maximum age; 0 or less means "never fresh"
 * @out_content_type: (out) (optional) (transfer full) (nullable): stored type
 *
 * Returns: (transfer full) (nullable): the cached body, or %NULL on a miss
 */
GBytes *
lrs_cache_lookup(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key,
	gint64        ttl_seconds,
	gchar       **out_content_type
){
	g_autofree gchar *hash = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *contents = NULL;
	GBytes *result;
	MemEntry *entry;
	GStatBuf st;
	gsize length;
	gint64 now;
	const gchar *newline;

	g_return_val_if_fail(LRS_IS_CACHE(self), NULL);
	g_return_val_if_fail(key != NULL, NULL);

	if (out_content_type != NULL)
		*out_content_type = NULL;
	if (ttl_seconds <= 0 || !namespace_is_valid(namespace_))
		return NULL;

	hash = lrs_cache_hash_key(namespace_, key);
	now = g_get_real_time() / G_USEC_PER_SEC;

	/* memory level */
	g_mutex_lock(&self->lock);
	entry = g_hash_table_lookup(self->entries, hash);
	if (entry != NULL) {
		if (now - entry->stored_at <= ttl_seconds) {
			touch_locked(self, entry);
			result = g_bytes_ref(entry->data);
			if (out_content_type != NULL)
				*out_content_type = g_strdup(entry->content_type);
			g_mutex_unlock(&self->lock);
			return result;
		}
		forget_locked(self, hash);
	}
	g_mutex_unlock(&self->lock);

	/* disk level */
	if (self->directory == NULL)
		return NULL;
	path = entry_path(self, namespace_, hash);
	if (g_stat(path, &st) != 0)
		return NULL;
	if (now - (gint64)st.st_mtime > ttl_seconds) {
		(void)g_unlink(path);
		return NULL;
	}
	if (!g_file_get_contents(path, &contents, &length, NULL))
		return NULL;
	if (length < strlen(DISK_MAGIC) || strncmp(contents, DISK_MAGIC, strlen(DISK_MAGIC)) != 0 ||
	    (newline = memchr(contents, '\n', length)) == NULL) {
		/* not ours or corrupt: discard rather than serve garbage */
		(void)g_unlink(path);
		return NULL;
	}
	{
		gsize header_len = (gsize)(newline - contents) + 1;
		g_autofree gchar *type = g_strndup(contents + strlen(DISK_MAGIC),
		                                   header_len - 1 - strlen(DISK_MAGIC));

		result = g_bytes_new(contents + header_len, length - header_len);
		g_mutex_lock(&self->lock);
		remember_locked(self, hash, result, type[0] != '\0' ? type : NULL,
		                (gint64)st.st_mtime);
		g_mutex_unlock(&self->lock);
		if (out_content_type != NULL && type[0] != '\0')
			*out_content_type = g_steal_pointer(&type);
	}
	return result;
}

/**
 * lrs_cache_store:
 * @self: a #LrsCache
 * @namespace_: entry namespace ([A-Za-z0-9_-], at most 32 bytes)
 * @key: entry key
 * @data: the body to cache
 * @content_type: (nullable): a media type to keep with it
 * @error: return location for a #GError
 *
 * Stores an entry in memory and, when a directory is configured, on disk.
 * A disk failure is reported but the memory entry is still kept.
 *
 * Returns: %TRUE if the entry reached every configured level
 */
gboolean
lrs_cache_store(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key,
	GBytes       *data,
	const gchar  *content_type,
	GError      **error
){
	g_autofree gchar *hash = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(GByteArray) buf = NULL;
	gconstpointer body;
	gsize body_len;

	g_return_val_if_fail(LRS_IS_CACHE(self), FALSE);
	g_return_val_if_fail(key != NULL && data != NULL, FALSE);

	if (!namespace_is_valid(namespace_)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "invalid cache namespace '%s'", namespace_ != NULL ? namespace_ : "");
		return FALSE;
	}
	if (content_type != NULL && strchr(content_type, '\n') != NULL)
		content_type = NULL;

	hash = lrs_cache_hash_key(namespace_, key);
	g_mutex_lock(&self->lock);
	remember_locked(self, hash, data, content_type, g_get_real_time() / G_USEC_PER_SEC);
	g_mutex_unlock(&self->lock);

	if (self->directory == NULL)
		return TRUE;

	path = entry_path(self, namespace_, hash);
	dir = g_path_get_dirname(path);
	if (g_mkdir_with_parents(dir, 0700) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT,
		            "cannot create cache directory %s: %s", dir, g_strerror(errno));
		return FALSE;
	}
	body = g_bytes_get_data(data, &body_len);
	buf = g_byte_array_sized_new((guint)(body_len + 64));
	g_byte_array_append(buf, (const guint8 *)DISK_MAGIC, (guint)strlen(DISK_MAGIC));
	if (content_type != NULL)
		g_byte_array_append(buf, (const guint8 *)content_type, (guint)strlen(content_type));
	g_byte_array_append(buf, (const guint8 *)"\n", 1);
	if (body_len > 0)
		g_byte_array_append(buf, body, (guint)body_len);
	return g_file_set_contents_full(path, (const gchar *)buf->data, (gssize)buf->len,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/**
 * lrs_cache_invalidate:
 * @self: a #LrsCache
 * @namespace_: entry namespace
 * @key: entry key
 *
 * Removes an entry from both levels.
 */
void
lrs_cache_invalidate(
	LrsCache     *self,
	const gchar  *namespace_,
	const gchar  *key
){
	g_autofree gchar *hash = NULL;
	g_autofree gchar *path = NULL;

	g_return_if_fail(LRS_IS_CACHE(self));
	if (!namespace_is_valid(namespace_) || key == NULL)
		return;

	hash = lrs_cache_hash_key(namespace_, key);
	g_mutex_lock(&self->lock);
	forget_locked(self, hash);
	g_mutex_unlock(&self->lock);
	if (self->directory != NULL) {
		path = entry_path(self, namespace_, hash);
		(void)g_unlink(path);
	}
}

typedef struct
{
	gchar   *path;
	gint64   mtime;
	guint64  size;
} DiskFile;

static void
disk_file_free(
	gpointer  data
){
	DiskFile *file = data;

	g_free(file->path);
	g_free(file);
}

static gint
compare_mtime(
	gconstpointer  a,
	gconstpointer  b
){
	const DiskFile *fa = *(const DiskFile * const *)a;
	const DiskFile *fb = *(const DiskFile * const *)b;

	return (fa->mtime > fb->mtime) - (fa->mtime < fb->mtime);
}

/* Collects every regular file below @dir (namespace/shard/entry). */
static void
collect_files(
	const gchar  *dir,
	guint         depth,
	GPtrArray    *out
){
	g_autoptr(GDir) handle = NULL;
	const gchar *name;

	handle = g_dir_open(dir, 0, NULL);
	if (handle == NULL)
		return;
	while ((name = g_dir_read_name(handle)) != NULL) {
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		GStatBuf st;

		if (g_lstat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode) && depth < 2) {
			collect_files(path, depth + 1, out);
		} else if (S_ISREG(st.st_mode) && depth == 2) {
			DiskFile *file = g_new0(DiskFile, 1);

			file->path = g_steal_pointer(&path);
			file->mtime = (gint64)st.st_mtime;
			file->size = (guint64)st.st_size;
			g_ptr_array_add(out, file);
		}
	}
}

/**
 * lrs_cache_sweep:
 * @self: a #LrsCache
 * @max_age_seconds: entries older than this are removed
 *
 * Removes expired disk entries, then the oldest remaining ones until the
 * disk budget is met. Only files in the cache's own three-level layout are
 * considered, so a misconfigured cache.dir cannot delete unrelated files
 * outside that structure.
 *
 * Returns: the number of entries removed
 */
guint
lrs_cache_sweep(
	LrsCache  *self,
	gint64     max_age_seconds
){
	g_autoptr(GPtrArray) files = NULL;
	guint64 total;
	guint removed;
	gint64 now;
	guint i;

	g_return_val_if_fail(LRS_IS_CACHE(self), 0);
	if (self->directory == NULL)
		return 0;

	files = g_ptr_array_new_with_free_func(disk_file_free);
	collect_files(self->directory, 0, files);
	g_ptr_array_sort(files, compare_mtime);

	now = g_get_real_time() / G_USEC_PER_SEC;
	total = 0;
	for (i = 0; i < files->len; i++)
		total += ((DiskFile *)g_ptr_array_index(files, i))->size;

	removed = 0;
	for (i = 0; i < files->len; i++) {
		DiskFile *file = g_ptr_array_index(files, i);
		gboolean expired = now - file->mtime > max_age_seconds;
		gboolean over_budget = self->max_disk_bytes > 0 && total > self->max_disk_bytes;

		if (!expired && !over_budget)
			break; /* sorted oldest first: the rest are newer and fit */
		if (g_unlink(file->path) == 0) {
			removed++;
			total -= file->size;
		}
	}
	return removed;
}
