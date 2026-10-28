/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-cache.c - memory LRU, disk persistence, TTL, sweep */

#include "support/lrs-test-support.h"

#include <glib/gstdio.h>
#include <string.h>
#include <utime.h>

static gchar *
cache_dir(void)
{
	return g_build_filename(g_get_user_cache_dir(), "lrs-cache-test", NULL);
}

static void
test_roundtrip(void)
{
	g_autofree gchar *dir = cache_dir();
	g_autoptr(LrsCache) cache = lrs_cache_new(dir, 8, 0);
	g_autoptr(LrsCache) fresh = NULL;
	g_autoptr(GBytes) body = g_bytes_new_static("hello\0world", 11);
	g_autoptr(GBytes) hit = NULL;
	g_autoptr(GBytes) disk_hit = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *disk_type = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_true(lrs_cache_store(cache, "engine", "GET https://x/?q=1", body, "text/html", &error));
	g_assert_no_error(error);
	hit = lrs_cache_lookup(cache, "engine", "GET https://x/?q=1", 60, &type);
	g_assert_nonnull(hit);
	g_assert_true(g_bytes_equal(hit, body));
	g_assert_cmpstr(type, ==, "text/html");

	/* a new instance has an empty memory level: this hit comes from disk,
	 * binary-safe and with the content type intact */
	fresh = lrs_cache_new(dir, 8, 0);
	disk_hit = lrs_cache_lookup(fresh, "engine", "GET https://x/?q=1", 60, &disk_type);
	g_assert_nonnull(disk_hit);
	g_assert_true(g_bytes_equal(disk_hit, body));
	g_assert_cmpstr(disk_type, ==, "text/html");

	/* other keys and namespaces miss */
	g_assert_null(lrs_cache_lookup(fresh, "engine", "GET https://x/?q=2", 60, NULL));
	g_assert_null(lrs_cache_lookup(fresh, "media", "GET https://x/?q=1", 60, NULL));
	/* a TTL of zero is never fresh */
	g_assert_null(lrs_cache_lookup(fresh, "engine", "GET https://x/?q=1", 0, NULL));
}

static void
test_expiry(void)
{
	g_autofree gchar *dir = cache_dir();
	g_autoptr(LrsCache) cache = lrs_cache_new(dir, 0, 0);
	g_autoptr(GBytes) body = g_bytes_new_static("x", 1);
	g_autofree gchar *hash = lrs_cache_hash_key("engine", "old");
	g_autofree gchar *shard = g_strndup(hash, 2);
	g_autofree gchar *path = g_build_filename(dir, "engine", shard, hash, NULL);
	struct utimbuf times;

	g_assert_true(lrs_cache_store(cache, "engine", "old", body, NULL, NULL));
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	/* age the entry by an hour */
	times.actime = times.modtime = (time_t)(g_get_real_time() / G_USEC_PER_SEC - 3600);
	g_assert_cmpint(utime(path, &times), ==, 0);
	g_assert_null(lrs_cache_lookup(cache, "engine", "old", 60, NULL));
	/* an expired entry is removed on lookup */
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
}

static void
test_lru(void)
{
	g_autoptr(LrsCache) cache = lrs_cache_new(NULL, 2, 0);
	g_autoptr(GBytes) a = g_bytes_new_static("a", 1);
	g_autoptr(GBytes) b = g_bytes_new_static("b", 1);
	g_autoptr(GBytes) c = g_bytes_new_static("c", 1);
	g_autoptr(GBytes) touched = NULL;
	g_autoptr(GBytes) gone = NULL;
	g_autoptr(GBytes) kept = NULL;

	lrs_cache_store(cache, "ns", "a", a, NULL, NULL);
	lrs_cache_store(cache, "ns", "b", b, NULL, NULL);
	touched = lrs_cache_lookup(cache, "ns", "a", 60, NULL);
	g_assert_nonnull(touched);
	lrs_cache_store(cache, "ns", "c", c, NULL, NULL);
	/* "b" was least recently used */
	gone = lrs_cache_lookup(cache, "ns", "b", 60, NULL);
	kept = lrs_cache_lookup(cache, "ns", "a", 60, NULL);
	g_assert_null(gone);
	g_assert_nonnull(kept);
	g_assert_null(lrs_cache_get_directory(cache));
}

static void
test_corrupt_and_invalid(void)
{
	g_autofree gchar *dir = cache_dir();
	g_autoptr(LrsCache) cache = lrs_cache_new(dir, 0, 0);
	g_autoptr(GBytes) body = g_bytes_new_static("x", 1);
	g_autofree gchar *hash = lrs_cache_hash_key("engine", "corrupt");
	g_autofree gchar *shard = g_strndup(hash, 2);
	g_autofree gchar *path = g_build_filename(dir, "engine", shard, hash, NULL);
	g_autoptr(GError) error = NULL;

	g_assert_true(lrs_cache_store(cache, "engine", "corrupt", body, NULL, NULL));
	g_assert_true(g_file_set_contents(path, "garbage without magic", -1, NULL));
	g_assert_null(lrs_cache_lookup(cache, "engine", "corrupt", 60, NULL));
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	/* namespaces become directory names: no traversal, no oddities */
	g_assert_false(lrs_cache_store(cache, "../etc", "k", body, NULL, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_assert_null(lrs_cache_lookup(cache, "a/b", "k", 60, NULL));
	g_assert_null(lrs_cache_lookup(cache, "", "k", 60, NULL));

	lrs_cache_invalidate(cache, "engine", "corrupt");
}

static void
test_sweep(void)
{
	g_autofree gchar *dir = cache_dir();
	g_autoptr(LrsCache) cache = lrs_cache_new(dir, 0, 3000);
	g_autofree gchar *unrelated = g_build_filename(dir, "README", NULL);
	gchar *payload = g_strnfill(1000, 'z');
	g_autoptr(GBytes) body = g_bytes_new_take(payload, 1000);
	guint i;

	g_mkdir_with_parents(dir, 0700);
	g_assert_true(g_file_set_contents(unrelated, "not a cache entry", -1, NULL));
	for (i = 0; i < 5; i++) {
		g_autofree gchar *key = g_strdup_printf("k%u", i);

		g_assert_true(lrs_cache_store(cache, "engine", key, body, NULL, NULL));
	}
	/* 5 entries of ~1 KiB over a 3000-byte budget: the oldest go */
	g_assert_cmpuint(lrs_cache_sweep(cache, 3600), >=, 2);
	g_assert_cmpuint(lrs_cache_sweep(cache, 3600), ==, 0);
	/* files outside the cache's own layout are never touched */
	g_assert_true(g_file_test(unrelated, G_FILE_TEST_EXISTS));
	/* max age 0: everything older than now goes */
	g_usleep(1100 * 1000);
	g_assert_cmpuint(lrs_cache_sweep(cache, 0), >=, 1);
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/cache/roundtrip", test_roundtrip);
	g_test_add_func("/cache/expiry", test_expiry);
	g_test_add_func("/cache/lru", test_lru);
	g_test_add_func("/cache/corrupt-and-invalid", test_corrupt_and_invalid);
	g_test_add_func("/cache/sweep", test_sweep);
	return g_test_run();
}
