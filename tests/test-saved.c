/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-saved.c - saved queries (lrs-saved.c) and LQL feeds (lrs-lql-feed.c) */

#include "support/lrs-test-support.h"

#include <string.h>
#include <sys/stat.h>
#include <glib/gstdio.h>

/*
 * The saved-queries file in this test's isolated XDG data directory, and
 * LQL results from the offline `data` source, so nothing touches the
 * network or the real home directory.
 */

static gchar *
test_path(void)
{
	return g_build_filename(g_get_user_data_dir(), "libresearch", "saved.yaml", NULL);
}

/* Runs @text (offline: the data source) on a private main context. */
static LrsLqlResult *
run(
	LrsContext   *context,
	const gchar  *text
){
	g_autoptr(GError) error = NULL;
	LrsLqlResult *result = lrs_lql_run_sync(context, text, NULL, NULL, FALSE, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	return result;
}

static guint
count(
	const gchar  *haystack,
	const gchar  *needle
){
	const gchar *p;
	guint n = 0;

	for (p = haystack; (p = strstr(p, needle)) != NULL; p += strlen(needle))
		n++;
	return n;
}

/* names: safe in a URL path and a file name */
static void
test_names(void)
{
	g_assert_true(lrs_saved_name_is_valid("sabaton"));
	g_assert_true(lrs_saved_name_is_valid("gtk-4_news"));
	g_assert_true(lrs_saved_name_is_valid("0day"));
	g_assert_false(lrs_saved_name_is_valid(NULL));
	g_assert_false(lrs_saved_name_is_valid(""));
	g_assert_false(lrs_saved_name_is_valid("Sabaton"));
	g_assert_false(lrs_saved_name_is_valid("-dash"));
	g_assert_false(lrs_saved_name_is_valid("../etc"));
	g_assert_false(lrs_saved_name_is_valid("a b"));
	g_assert_false(lrs_saved_name_is_valid("a/b"));
	g_assert_true(lrs_saved_name_is_valid("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
	g_assert_false(lrs_saved_name_is_valid("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
}

/* add, list, lookup, replace, limits and remove, on disk */
static void
test_store(void)
{
	g_autofree gchar *path = test_path();
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsSavedQuery) first = NULL;
	g_autoptr(LrsSavedQuery) again = NULL;
	g_autoptr(LrsSavedQuery) replaced = NULL;
	g_autoptr(GPtrArray) queries = NULL;
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *key = NULL;
	GStatBuf st;

	/* nothing saved: an empty list, and no file yet */
	queries = lrs_saved_list(path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(queries->len, ==, 0);
	g_clear_pointer(&queries, g_ptr_array_unref);

	/* a new query gets a 128-bit key; the file and directory are private */
	first = lrs_saved_add(path, "news", "data [{a: 1}]", "a note", FALSE, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(first->name, ==, "news");
	g_assert_cmpstr(first->description, ==, "a note");
	g_assert_cmpuint(strlen(first->key), ==, 32);
	g_assert_cmpint(first->created, >, 0);
	key = g_strdup(first->key);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	g_assert_cmpint(g_stat(dir, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0700);
	g_assert_true(lrs_saved_query_key_matches(first, key));
	g_assert_false(lrs_saved_query_key_matches(first, NULL));
	g_assert_false(lrs_saved_query_key_matches(first, "0123"));
	g_assert_false(lrs_saved_query_key_matches(first, "00000000000000000000000000000000"));

	/* read back from the file */
	again = lrs_saved_lookup(path, "news", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(again->query, ==, "data [{a: 1}]");
	g_assert_cmpstr(again->key, ==, key);
	g_assert_cmpint(again->created, ==, first->created);

	/* the same name twice is refused unless replacing; a replacement
	 * keeps the key */
	g_assert_null(lrs_saved_add(path, "news", "data [{a: 2}]", NULL, FALSE, 0, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	replaced = lrs_saved_add(path, "news", "data [{a: 2}]", NULL, TRUE, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(replaced->key, ==, key);
	g_assert_cmpstr(replaced->query, ==, "data [{a: 2}]");
	g_assert_null(replaced->description);

	/* bad names, empty queries and the limit */
	g_assert_null(lrs_saved_add(path, "Bad", "data [{a: 1}]", NULL, FALSE, 0, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(lrs_saved_add(path, "empty", "  \n", NULL, FALSE, 0, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);
	g_assert_null(lrs_saved_add(path, "second", "data [{a: 1}]", NULL, FALSE, 1, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_TOO_LARGE);
	g_clear_error(&error);
	{
		g_autoptr(LrsSavedQuery) second = lrs_saved_add(path, "second", "data [{b: 1}]", NULL, FALSE, 2, &error);

		g_assert_no_error(error);
		g_assert_cmpstr(second->key, !=, key);
	}

	/* the list keeps the order of saving */
	queries = lrs_saved_list(path, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(queries->len, ==, 2);
	g_assert_cmpstr(((LrsSavedQuery *)g_ptr_array_index(queries, 0))->name, ==, "news");
	g_assert_cmpstr(((LrsSavedQuery *)g_ptr_array_index(queries, 1))->name, ==, "second");
	g_clear_pointer(&queries, g_ptr_array_unref);

	/* remove */
	g_assert_true(lrs_saved_remove(path, "news", &error));
	g_assert_no_error(error);
	g_assert_false(lrs_saved_remove(path, "news", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_null(lrs_saved_lookup(path, "news", &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND);
	g_clear_error(&error);
}

/* a file from elsewhere (another schema, junk) is refused, never rewritten */
static void
test_foreign_file(void)
{
	g_autofree gchar *path = test_path();
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autofree gchar *contents = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, "schema: something.else/2\nqueries: []\n", -1, NULL));
	g_assert_null(lrs_saved_list(path, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
	g_clear_error(&error);
	g_assert_null(lrs_saved_add(path, "x", "data [{a: 1}]", NULL, FALSE, 0, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
	g_clear_error(&error);
	g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
	g_assert_cmpstr(contents, ==, "schema: something.else/2\nqueries: []\n");

	g_assert_true(g_file_set_contents(path, "schema: libresearch.saved/1\nqueries:\n  - name: \"../x\"\n"
	                                        "    query: q\n    key: 0123456789abcdef\n", -1, NULL));
	g_assert_null(lrs_saved_list(path, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_PARSE);
}

/* the history: first-seen times stay, new rows are added, and pruning
 * forgets the oldest rows that are gone, never a current one */
static void
test_history(void)
{
	g_autoptr(LrsContext) context = lrs_test_context("search:\n  infoboxes: false\n");
	g_autofree gchar *path = test_path();
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsSavedQuery) added = NULL;
	g_autoptr(LrsSavedQuery) one = NULL;
	g_autoptr(LrsSavedQuery) two = NULL;
	g_autoptr(LrsSavedQuery) pruned = NULL;
	g_autoptr(LrsSavedQuery) reread = NULL;
	g_autoptr(LrsLqlResult) r1 = run(context, "data [{url: \"https://a.example/1\"}, {url: \"https://a.example/2\"}]");
	g_autoptr(LrsLqlResult) r2 = run(context, "data [{url: \"https://a.example/2\"}, {url: \"https://a.example/3\"}]");
	g_autoptr(LrsLqlResult) r3 = run(context, "data [{url: \"https://a.example/4\"}]");
	gint64 first_seen;

	added = lrs_saved_add(path, "watch", "data [{a: 1}]", NULL, FALSE, 0, &error);
	g_assert_no_error(error);
	one = lrs_saved_record(path, "watch", r1, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_hash_table_size(one->seen), ==, 2);
	first_seen = *(gint64 *)g_hash_table_lookup(one->seen, "https://a.example/2");

	/* a row seen again keeps its time; a new one gets a later time */
	g_usleep(2000);
	two = lrs_saved_record(path, "watch", r2, 0, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_hash_table_size(two->seen), ==, 3);
	g_assert_cmpint(*(gint64 *)g_hash_table_lookup(two->seen, "https://a.example/2"), ==, first_seen);
	g_assert_cmpint(*(gint64 *)g_hash_table_lookup(two->seen, "https://a.example/3"), >, first_seen);

	/* over the limit of 2: the oldest gone rows go, the current one stays */
	pruned = lrs_saved_record(path, "watch", r3, 2, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_hash_table_size(pruned->seen), ==, 2);
	g_assert_true(g_hash_table_contains(pruned->seen, "https://a.example/4"));
	g_assert_true(g_hash_table_contains(pruned->seen, "https://a.example/3"));

	/* it is on disk, at microsecond precision */
	reread = lrs_saved_lookup(path, "watch", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_hash_table_size(reread->seen), ==, 2);
	g_assert_cmpint(*(gint64 *)g_hash_table_lookup(reread->seen, "https://a.example/3"), ==,
	                *(gint64 *)g_hash_table_lookup(two->seen, "https://a.example/3"));

	/* replacing with another query forgets the history; the same keeps it */
	{
		g_autoptr(LrsSavedQuery) same = lrs_saved_add(path, "watch", "data [{a: 1}]", "note", TRUE, 0, &error);
		g_autoptr(LrsSavedQuery) other = NULL;

		g_assert_no_error(error);
		g_assert_cmpuint(g_hash_table_size(same->seen), ==, 2);
		other = lrs_saved_add(path, "watch", "data [{b: 1}]", NULL, TRUE, 0, &error);
		g_assert_no_error(error);
		g_assert_cmpuint(g_hash_table_size(other->seen), ==, 0);
	}

	/* an unknown name */
	g_assert_null(lrs_saved_record(path, "nope", r1, 0, &error));
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NOT_FOUND);
}

/* how rows become feed items: link, title, description, guid, pubDate */
static void
test_feed_items(void)
{
	g_autoptr(LrsContext) context = lrs_test_context("search:\n  infoboxes: false\n");
	g_autoptr(LrsLqlResult) result = run(context,
		"data [{title: \"Result <1>\", url: \"https://r.example/1\", snippet: \"s & t <img src=x onerror=alert(1)>\", "
		"published: timestamp(\"2026-11-03T14:05:09Z\")}, "
		"{song: link(\"Primo Victoria\", \"https://genius.com/x\"), artist: \"Sabaton\"}, "
		"{n: 42, word: \"line one\\nline two\"}, "
		"{n: 7}]");
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autofree gchar *rss = NULL;
	g_autofree gchar *guid_hash = NULL;
	g_autofree gchar *guid_again = NULL;
	gint64 when = G_GINT64_CONSTANT(1762178709) * G_USEC_PER_SEC;   /* 2025-11-03T14:05:09Z, a Monday */

	/* a search-like row: its url, title, snippet and published */
	g_hash_table_insert(seen, g_strdup("https://genius.com/x"), g_memdup2(&when, sizeof when));
	rss = lrs_lql_result_to_rss(result, "libresearch: t", "https://s.example/saved#saved-t", NULL, seen);
	g_assert_cmpuint(count(rss, "<item>"), ==, 4);
	g_assert_nonnull(strstr(rss, "<title>Result &lt;1&gt;</title>"));
	g_assert_nonnull(strstr(rss, "<link>https://r.example/1</link>"));
	g_assert_nonnull(strstr(rss, "<guid isPermaLink=\"true\">https://r.example/1</guid>"));
	/* descriptions are HTML to a feed reader: row text is escaped as HTML,
	 * then as XML, so markup in a snippet arrives as text */
	g_assert_nonnull(strstr(rss, "<description>s &amp;amp; t &amp;lt;img src=x onerror=alert(1)&amp;gt;</description>"));
	g_assert_null(strstr(rss, "&lt;img"));
	g_assert_nonnull(strstr(rss, "<pubDate>Tue, 03 Nov 2026 14:05:09 +0000</pubDate>"));
	g_assert_nonnull(strstr(rss, "<link>https://s.example/saved#saved-t</link>"));
	g_assert_null(strstr(rss, "<script"));

	/* a link() value is the link and the title; first-seen is its date */
	g_assert_nonnull(strstr(rss, "<title>Primo Victoria</title>"));
	g_assert_nonnull(strstr(rss, "<link>https://genius.com/x</link>"));
	g_assert_nonnull(strstr(rss, "<pubDate>Mon, 03 Nov 2025 14:05:09 +0000</pubDate>"));
	g_assert_nonnull(strstr(rss, "<description>song: Primo Victoria&lt;br&gt;\nartist: Sabaton</description>"));

	/* no link: the first string is the title, the columns the description,
	 * and a hash of the row the guid, the same on every run */
	g_assert_nonnull(strstr(rss, "<title>line one\nline two</title>"));
	g_assert_nonnull(strstr(rss, "<description>n: 42&lt;br&gt;\nword: line one&lt;br&gt;\nline two</description>"));
	g_assert_nonnull(strstr(rss, "<title>Row 4</title>"));
	g_assert_cmpuint(count(rss, "<guid isPermaLink=\"false\">urn:sha256:"), ==, 2);
	guid_hash = lrs_lql_row_guid(result->table, lql_table_get_row(result->table, 3));
	{
		g_autoptr(LrsLqlResult) again = run(context, "data [{n: 7}]");

		guid_again = lrs_lql_row_guid(again->table, lql_table_get_row(again->table, 0));
	}
	g_assert_true(g_str_has_prefix(guid_hash, "urn:sha256:"));
	g_assert_cmpuint(strlen(guid_hash), ==, 11 + 64);
	g_assert_cmpstr(guid_hash, ==, guid_again);
}

/* a saved query's feed: named after it, described by its note */
static void
test_saved_feed(void)
{
	g_autoptr(LrsContext) context = lrs_test_context("search:\n  infoboxes: false\n");
	g_autofree gchar *path = test_path();
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsSavedQuery) added = NULL;
	g_autoptr(LrsSavedQuery) recorded = NULL;
	g_autoptr(LrsLqlResult) result = run(context, "data [{t: \"x\"}]");
	g_autoptr(JsonNode) json = NULL;
	g_autofree gchar *rss = NULL;
	g_autofree gchar *text = NULL;

	added = lrs_saved_add(path, "notes", "data [{t: \"x\"}]", "my <note>", FALSE, 0, &error);
	g_assert_no_error(error);
	recorded = lrs_saved_record(path, "notes", result, 0, &error);
	g_assert_no_error(error);
	rss = lrs_saved_feed(recorded, result, "https://s.example/saved#saved-notes");
	g_assert_nonnull(strstr(rss, "<title>libresearch: notes</title>"));
	g_assert_nonnull(strstr(rss, "<description>my &amp;lt;note&amp;gt;</description>"));
	g_assert_cmpuint(count(rss, "<pubDate>"), ==, 1);

	/* the machine form leaves the key out (it is only in feed_url) */
	json = lrs_saved_query_to_json(recorded, "https://s.example/feeds/notes?key=k");
	text = lrs_json_to_string(json, FALSE);
	g_assert_nonnull(strstr(text, "\"name\":\"notes\""));
	g_assert_nonnull(strstr(text, "\"seen\":1"));
	g_assert_nonnull(strstr(text, "\"feed_url\":\"https://s.example/feeds/notes?key=k\""));
	g_assert_null(strstr(text, recorded->key));
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add_func("/saved/names", test_names);
	g_test_add_func("/saved/store", test_store);
	g_test_add_func("/saved/foreign-file", test_foreign_file);
	g_test_add_func("/saved/history", test_history);
	g_test_add_func("/saved/feed-items", test_feed_items);
	g_test_add_func("/saved/feed", test_saved_feed);
	return g_test_run();
}
