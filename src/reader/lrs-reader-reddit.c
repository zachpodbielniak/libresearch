/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-reddit.c - Reddit threads through their .json form */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "core/lrs-url.h"

#include <string.h>

/*
 * A Reddit thread is available as JSON by appending ".json" to its URL:
 *
 *   https://www.reddit.com/r/SUB/comments/ID/SLUG/.json?raw_json=1&limit=N&depth=D
 *
 * The answer is two listings: the post, then the comment tree. The post's
 * Markdown and every comment down to reader.reddit_depth (at most
 * reader.reddit_comments, in Reddit's order) go into the "thread" member,
 * comments flattened in reading order with their "depth". redd.it short
 * links are read from www.reddit.com. Reddit often refuses clients it
 * does not know (403, 429); the read is then tried once more on
 * old.reddit.com, and a second refusal is the read's error.
 */

typedef struct
{
	gboolean  retried;
} RedditData;

static gboolean
reddit_match(
	LrsConfig  *config,
	GUri       *uri
){
	const gchar *host = g_uri_get_host(uri);
	const gchar *path = g_uri_get_path(uri);

	if (g_strcmp0(host, "redd.it") == 0)
		return strlen(path) > 1 && strchr(path + 1, '/') == NULL;
	if (!lrs_url_host_matches(host, "reddit.com") && !lrs_reader_site_match(config, "reddit", host, NULL))
		return FALSE;
	return strstr(path, "/comments/") != NULL;
}

/* The .json URL of the thread, on @host (NULL keeps the page's). */
static gchar *
json_url(
	LrsReaderJob  *job,
	const gchar   *host
){
	g_autofree gchar *origin = NULL;
	g_autofree gchar *path = NULL;
	guint limit = (guint)CLAMP(lrs_config_get_int(job->config, "reader.reddit_comments"), 1, 500);
	guint depth = (guint)lrs_config_get_int(job->config, "reader.reddit_depth");

	if (g_strcmp0(g_uri_get_host(job->uri), "redd.it") == 0) {
		origin = g_strdup_printf("https://%s", host != NULL ? host : "www.reddit.com");
		path = g_strdup_printf("/comments%s", g_uri_get_path(job->uri));
	} else {
		origin = host != NULL ? g_strdup_printf("%s://%s", g_uri_get_scheme(job->uri), host)
		                      : lrs_reader_origin(job->uri);
		path = g_strdup(g_uri_get_path(job->uri));
	}
	while (g_str_has_suffix(path, "/"))
		path[strlen(path) - 1] = '\0';
	if (g_str_has_suffix(path, ".json"))
		path[strlen(path) - 5] = '\0';
	return g_strdup_printf("%s%s/.json?raw_json=1&limit=%u&depth=%u", origin, path, limit, depth + 1);
}

static JsonObject *
child_data(
	JsonNode  *child
){
	JsonObject *o = child != NULL && JSON_NODE_HOLDS_OBJECT(child) ? json_node_get_object(child) : NULL;

	if (o == NULL || !json_object_has_member(o, "data") || !JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, "data")))
		return NULL;
	return json_object_get_object_member(o, "data");
}

/* The children array of a listing ({"kind": "Listing", "data": {"children": [...]}}). */
static JsonArray *
listing_children(
	JsonNode  *listing
){
	JsonObject *data = child_data(listing);

	if (data == NULL || !json_object_has_member(data, "children") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(data, "children")))
		return NULL;
	return json_object_get_array_member(data, "children");
}

/* Appends the comments of @children (and their replies) to @out. */
static void
add_comments(
	LrsReaderJob  *job,
	JsonArray     *children,
	guint          depth,
	JsonArray     *out
){
	guint max = (guint)lrs_config_get_int(job->config, "reader.reddit_comments");
	guint max_depth = (guint)lrs_config_get_int(job->config, "reader.reddit_depth");
	guint i;

	for (i = 0; children != NULL && i < json_array_get_length(children) && json_array_get_length(out) < max; i++) {
		JsonNode *child = json_array_get_element(children, i);
		JsonObject *data = child_data(child);
		JsonObject *comment;
		JsonArray *blocks;
		const gchar *author;

		if (data == NULL || g_strcmp0(lrs_reader_json_string(json_node_get_object(child), "kind"), "t1") != 0)
			continue;
		author = lrs_reader_json_string(data, "author");
		comment = json_object_new();
		blocks = json_array_new();
		lrs_reader_set_string(comment, "author", author);
		lrs_reader_take_string(comment, "published",
		                       lrs_reader_epoch_to_iso((gint64)json_object_get_double_member_with_default(data, "created_utc", 0)));
		json_object_set_int_member(comment, "score", json_object_get_int_member_with_default(data, "score", 0));
		json_object_set_int_member(comment, "depth", depth);
		lrs_reader_blocks_from_markdown(blocks, lrs_reader_json_string(data, "body"), job->url, job->url, NULL);
		json_object_set_array_member(comment, "blocks", blocks);
		json_array_add_object_element(out, comment);
		if (depth + 1 < max_depth && json_object_has_member(data, "replies") &&
		    JSON_NODE_HOLDS_OBJECT(json_object_get_member(data, "replies")))
			add_comments(job, listing_children(json_object_get_member(data, "replies")), depth + 1, out);
	}
}

static void reddit_fetch(LrsReaderJob *job, const gchar *host);

static void
on_thread(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	RedditData *d = job->data;
	g_autoptr(GError) parse_error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonArray) post_blocks = json_array_new();
	JsonArray *posts;
	JsonObject *post_data;
	JsonObject *page;
	JsonObject *facts;
	JsonObject *thread;
	JsonObject *post;
	JsonArray *comments;
	const gchar *link;
	const gchar *hint;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		/* Reddit refuses unknown clients now and then: one more try */
		if (!d->retried && g_strcmp0(g_uri_get_host(job->uri), "old.reddit.com") != 0 && error != NULL &&
		    error->domain == LRS_ERROR && (error->code == LRS_ERROR_BLOCKED || error->code == LRS_ERROR_HTTP)) {
			d->retried = TRUE;
			reddit_fetch(job, "old.reddit.com");
			return;
		}
		lrs_reader_job_fail_fetch(job, "the thread (Reddit often refuses automated clients)", error);
		return;
	}
	root = lrs_reader_parse_json(body, &parse_error);
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root) || json_array_get_length(json_node_get_array(root)) < 1) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "reddit: %s",
		                    parse_error != NULL ? parse_error->message : "not a thread");
		return;
	}
	posts = listing_children(json_array_get_element(json_node_get_array(root), 0));
	post_data = posts != NULL && json_array_get_length(posts) > 0 ? child_data(json_array_get_element(posts, 0)) : NULL;
	if (post_data == NULL) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "reddit: the thread has no post");
		return;
	}

	page = lrs_reader_page_new("thread", job->adapter->id, "Reddit", job->url);
	lrs_reader_set_string(page, "title", lrs_reader_json_string(post_data, "title"));
	lrs_reader_set_string(page, "author", lrs_reader_json_string(post_data, "author"));
	lrs_reader_take_string(page, "published",
	                       lrs_reader_epoch_to_iso((gint64)json_object_get_double_member_with_default(post_data, "created_utc", 0)));
	facts = json_object_get_object_member(page, "facts");
	lrs_reader_set_string(facts, "subreddit", lrs_reader_json_string(post_data, "subreddit_name_prefixed"));
	json_object_set_int_member(facts, "score", json_object_get_int_member_with_default(post_data, "score", 0));
	json_object_set_int_member(facts, "comments", json_object_get_int_member_with_default(post_data, "num_comments", 0));
	if (json_object_get_boolean_member_with_default(post_data, "over_18", FALSE))
		json_object_set_boolean_member(facts, "nsfw", TRUE);

	/* the post: its text, or what it links to */
	lrs_reader_blocks_from_markdown(post_blocks, lrs_reader_json_string(post_data, "selftext"), job->url, job->url, NULL);
	link = lrs_reader_json_string(post_data, "url_overridden_by_dest");
	hint = lrs_reader_json_string(post_data, "post_hint");
	if (link != NULL && g_strcmp0(hint, "image") == 0) {
		lrs_reader_blocks_add_image(post_blocks, link, lrs_reader_json_string(post_data, "title"));
	} else if (link != NULL && !json_object_get_boolean_member_with_default(post_data, "is_self", FALSE)) {
		g_autofree gchar *text = g_strdup_printf("Link: %s", link);

		json_object_set_string_member(facts, "link", link);
		lrs_reader_blocks_add_paragraph(post_blocks, text);
	}
	post = json_object_new();
	lrs_reader_set_string(post, "author", lrs_reader_json_string(page, "author"));
	lrs_reader_set_string(post, "published", lrs_reader_json_string(page, "published"));
	json_object_set_int_member(post, "score", json_object_get_int_member_with_default(post_data, "score", 0));
	json_object_set_array_member(post, "blocks", json_array_ref(post_blocks));

	comments = json_array_new();
	if (json_array_get_length(json_node_get_array(root)) > 1)
		add_comments(job, listing_children(json_array_get_element(json_node_get_array(root), 1)), 0, comments);
	thread = json_object_new();
	json_object_set_object_member(thread, "post", post);
	json_object_set_array_member(thread, "comments", comments);

	lrs_reader_page_set_body(page, post_blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	json_object_set_object_member(page, "thread", thread);
	lrs_reader_job_return(job, page);
}

static void
reddit_fetch(
	LrsReaderJob  *job,
	const gchar   *host
){
	g_autofree gchar *url = json_url(job, host);

	lrs_reader_job_fetch(job, url, "application/json", on_thread);
}

static void
reddit_start(
	LrsReaderJob  *job
){
	job->data = g_new0(RedditData, 1);
	job->data_free = g_free;
	reddit_fetch(job, NULL);
}

const LrsReaderAdapter lrs_reader_adapter_reddit = {
	"reddit",
	"Reddit threads: the post and its comment tree, from the thread's .json",
	reddit_match,
	reddit_start,
};
