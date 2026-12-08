/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-stackexchange.c - Stack Overflow and the Stack Exchange network */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "core/lrs-url.h"
#include "core/lrs-text.h"

#include <string.h>

/*
 * Questions on the Stack Exchange network are read through its API
 * (reader.stackexchange_api), never by scraping the page:
 *
 *   1. /a/ID links first ask /answers/ID for their question;
 *   2. /questions/ID?site=SITE&filter=withbody   the question;
 *   3. /questions/ID/answers?...&sort=votes      its answers, accepted
 *      first, then by votes, at most reader.stackexchange_answers.
 *
 * The site parameter comes from the host: stackoverflow.com is
 * "stackoverflow", unix.stackexchange.com is "unix", ru.stackoverflow.com
 * is "ru.stackoverflow". Without reader.stackexchange_key the API allows
 * 300 requests a day per address. Posts are CC BY-SA (the version each
 * post's content_license names) and are attributed to their authors.
 */

typedef struct
{
	gchar       *site;
	gchar       *site_name;
	gint64       question_id;
	JsonObject  *question;     /* the API item */
} SeData;

static void
se_data_free(
	gpointer  data
){
	SeData *d = data;

	g_free(d->site);
	g_free(d->site_name);
	g_clear_pointer(&d->question, json_object_unref);
	g_free(d);
}

static const struct
{
	const gchar  *host;
	const gchar  *site;
	const gchar  *name;
} known_sites[] = {
	{ "stackoverflow.com", "stackoverflow", "Stack Overflow" },
	{ "superuser.com", "superuser", "Super User" },
	{ "serverfault.com", "serverfault", "Server Fault" },
	{ "askubuntu.com", "askubuntu", "Ask Ubuntu" },
	{ "mathoverflow.net", "mathoverflow.net", "MathOverflow" },
	{ "stackapps.com", "stackapps", "Stack Apps" },
};

/* The API site parameter and display name for @host, or FALSE. */
static gboolean
site_for(
	const gchar  *host,
	gchar       **out_site,
	gchar       **out_name
){
	guint i;

	if (host == NULL)
		return FALSE;
	if (g_str_has_prefix(host, "www."))
		host += 4;
	for (i = 0; i < G_N_ELEMENTS(known_sites); i++) {
		if (strcmp(host, known_sites[i].host) == 0) {
			*out_site = g_strdup(known_sites[i].site);
			*out_name = g_strdup(known_sites[i].name);
			return TRUE;
		}
	}
	/* localised Stack Overflow: ru.stackoverflow.com */
	if (g_str_has_suffix(host, ".stackoverflow.com")) {
		*out_site = g_strndup(host, strlen(host) - strlen(".com"));
		*out_name = g_strdup("Stack Overflow");
		return TRUE;
	}
	/* unix.stackexchange.com, meta.unix.stackexchange.com */
	if (g_str_has_suffix(host, ".stackexchange.com") && strlen(host) > strlen(".stackexchange.com")) {
		*out_site = g_strndup(host, strlen(host) - strlen(".stackexchange.com"));
		*out_name = g_strdup_printf("%s Stack Exchange", *out_site);
		(*out_name)[0] = g_ascii_toupper((*out_name)[0]);
		return TRUE;
	}
	return FALSE;
}

/* The id after /questions/, /q/ or /a/; @is_answer says which. */
static gint64
post_id(
	GUri      *uri,
	gboolean  *is_answer
){
	const gchar *path = g_uri_get_path(uri);
	const gchar *prefixes[] = { "/questions/", "/q/", "/a/", NULL };
	guint i;

	for (i = 0; prefixes[i] != NULL; i++) {
		if (g_str_has_prefix(path, prefixes[i])) {
			const gchar *digits = path + strlen(prefixes[i]);
			gchar *end = NULL;
			gint64 id = g_ascii_strtoll(digits, &end, 10);

			if (end == digits || (*end != '\0' && *end != '/'))
				return 0;
			*is_answer = i == 2;
			return id;
		}
	}
	return 0;
}

static gboolean
stackexchange_match(
	LrsConfig  *config,
	GUri       *uri
){
	g_autofree gchar *site = NULL;
	g_autofree gchar *name = NULL;
	gboolean is_answer = FALSE;

	(void)config;
	return site_for(g_uri_get_host(uri), &site, &name) && post_id(uri, &is_answer) > 0;
}

/* "&key=..." when a key is configured, else "" */
static gchar *
key_param(
	LrsConfig  *config
){
	const gchar *key = lrs_config_get_string(config, "reader.stackexchange_key");
	g_autofree gchar *encoded = NULL;

	if (key == NULL || key[0] == '\0')
		return g_strdup("");
	encoded = g_uri_escape_string(key, NULL, FALSE);
	return g_strdup_printf("&key=%s", encoded);
}

/* The items array of an API answer; fails the job and returns NULL when
 * the body is not one. */
static JsonArray *
api_items(
	LrsReaderJob  *job,
	GBytes        *body,
	JsonNode     **out_root
){
	g_autoptr(GError) error = NULL;
	JsonNode *root = lrs_reader_parse_json(body, &error);
	JsonObject *o;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "stackexchange: %s",
		                    error != NULL ? error->message : "not an object");
		if (root != NULL)
			json_node_unref(root);
		return NULL;
	}
	o = json_node_get_object(root);
	if (json_object_has_member(o, "error_message")) {
		lrs_reader_job_fail(job, LRS_ERROR_HTTP, "stackexchange: %s", lrs_reader_json_string(o, "error_message"));
		json_node_unref(root);
		return NULL;
	}
	if (!json_object_has_member(o, "items") || !JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, "items"))) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "stackexchange: the answer has no items");
		json_node_unref(root);
		return NULL;
	}
	*out_root = root;
	return json_object_get_array_member(o, "items");
}

static gchar *
owner_name(
	JsonObject  *item
){
	JsonObject *owner = json_object_has_member(item, "owner") &&
		JSON_NODE_HOLDS_OBJECT(json_object_get_member(item, "owner"))
		? json_object_get_object_member(item, "owner") : NULL;
	const gchar *name = lrs_reader_json_string(owner, "display_name");

	return name != NULL ? lrs_text_decode_entities(name) : NULL;
}

/* A post's shared members: score, author, published, licence, blocks. */
static JsonObject *
post_object(
	LrsReaderJob  *job,
	JsonObject    *item,
	const gchar   *url
){
	JsonObject *post = json_object_new();
	JsonArray *blocks = json_array_new();

	json_object_set_int_member(post, "score", json_object_get_int_member_with_default(item, "score", 0));
	lrs_reader_take_string(post, "author", owner_name(item));
	lrs_reader_take_string(post, "published",
	                       lrs_reader_epoch_to_iso(json_object_get_int_member_with_default(item, "creation_date", 0)));
	lrs_reader_set_string(post, "license", lrs_reader_json_string(item, "content_license"));
	lrs_reader_set_string(post, "url", url);
	lrs_reader_blocks_from_html(blocks, lrs_reader_json_string(item, "body"), -1, job->url, NULL);
	json_object_set_array_member(post, "blocks", blocks);
	return post;
}

static void
on_answers(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	SeData *d = job->data;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonArray) question_blocks = NULL;
	JsonArray *items;
	JsonArray *answers = json_array_new();
	JsonArray *tags = json_array_new();
	JsonObject *page;
	JsonObject *question;
	JsonObject *facts;
	g_autofree gchar *title = NULL;
	g_autoptr(GString) tag_text = g_string_new(NULL);
	gint64 accepted = json_object_get_int_member_with_default(d->question, "accepted_answer_id", 0);
	guint max_answers = (guint)lrs_config_get_int(job->config, "reader.stackexchange_answers");
	guint i;
	guint pass;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		json_array_unref(answers);
		json_array_unref(tags);
		lrs_reader_job_fail_fetch(job, "the answers", error);
		return;
	}
	items = api_items(job, body, &root);
	if (items == NULL) {
		json_array_unref(answers);
		json_array_unref(tags);
		return;
	}

	/* answers: the accepted one first, then by votes (the API's order) */
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < json_array_get_length(items) && json_array_get_length(answers) < max_answers; i++) {
			JsonObject *item = json_array_get_object_element(items, i);
			gboolean is_accepted = json_object_get_boolean_member_with_default(item, "is_accepted", FALSE) ||
			                       (accepted != 0 && json_object_get_int_member_with_default(item, "answer_id", -1) == accepted);
			g_autofree gchar *url = NULL;
			JsonObject *answer;

			if ((pass == 0) != is_accepted)
				continue;
			url = g_strdup_printf("%s://%s/a/%" G_GINT64_FORMAT, g_uri_get_scheme(job->uri), g_uri_get_host(job->uri),
			                      json_object_get_int_member_with_default(item, "answer_id", 0));
			answer = post_object(job, item, url);
			json_object_set_boolean_member(answer, "accepted", is_accepted);
			json_array_add_object_element(answers, answer);
		}
	}

	/* the question */
	page = lrs_reader_page_new("qa", job->adapter->id, d->site_name, job->url);
	title = lrs_text_decode_entities(lrs_reader_json_string(d->question, "title") != NULL
	                                 ? lrs_reader_json_string(d->question, "title") : "");
	lrs_reader_set_string(page, "title", title);
	question = post_object(job, d->question, lrs_reader_json_string(d->question, "link"));
	if (json_object_has_member(d->question, "tags") &&
	    JSON_NODE_HOLDS_ARRAY(json_object_get_member(d->question, "tags"))) {
		JsonArray *raw = json_object_get_array_member(d->question, "tags");

		for (i = 0; i < json_array_get_length(raw); i++) {
			const gchar *tag = json_array_get_string_element(raw, i);

			json_array_add_string_element(tags, tag);
			g_string_append_printf(tag_text, "%s%s", tag_text->len > 0 ? ", " : "", tag);
		}
	}
	json_object_set_array_member(question, "tags", tags);
	lrs_reader_set_string(page, "author", lrs_reader_json_string(question, "author"));
	lrs_reader_set_string(page, "published", lrs_reader_json_string(question, "published"));
	lrs_reader_take_string(page, "updated", lrs_reader_epoch_to_iso(
		json_object_get_int_member_with_default(d->question, "last_activity_date", 0)));
	lrs_reader_set_string(page, "license", lrs_reader_json_string(d->question, "content_license") != NULL
	                      ? lrs_reader_json_string(d->question, "content_license") : "CC BY-SA");
	lrs_reader_set_string(page, "attribution", "the question's and answers' authors, as named on each post");

	facts = json_object_get_object_member(page, "facts");
	json_object_set_int_member(facts, "score", json_object_get_int_member_with_default(d->question, "score", 0));
	json_object_set_int_member(facts, "views", json_object_get_int_member_with_default(d->question, "view_count", 0));
	json_object_set_int_member(facts, "answers", json_object_get_int_member_with_default(d->question, "answer_count", 0));
	json_object_set_boolean_member(facts, "has_accepted_answer", accepted != 0);
	if (tag_text->len > 0)
		json_object_set_string_member(facts, "tags", tag_text->str);

	/* the question's text is the page body too, for readers of sections */
	question_blocks = json_array_ref(json_object_get_array_member(question, "blocks"));
	lrs_reader_page_set_body(page, question_blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	json_object_set_object_member(page, "question", question);
	json_object_set_array_member(page, "answers", answers);
	lrs_reader_job_return(job, page);
}

static void
fetch_answers(
	LrsReaderJob  *job
){
	SeData *d = job->data;
	g_autofree gchar *key = key_param(job->config);
	g_autofree gchar *url = g_strdup_printf("%s/questions/%" G_GINT64_FORMAT "/answers?site=%s&filter=withbody"
	                                        "&sort=votes&order=desc&pagesize=%d%s",
	                                        lrs_config_get_string(job->config, "reader.stackexchange_api"),
	                                        d->question_id, d->site, 30, key);

	lrs_reader_job_fetch(job, url, "application/json", on_answers);
}

static void
on_question(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	SeData *d = job->data;
	g_autoptr(JsonNode) root = NULL;
	JsonArray *items;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the question", error);
		return;
	}
	items = api_items(job, body, &root);
	if (items == NULL)
		return;
	if (json_array_get_length(items) == 0) {
		lrs_reader_job_fail(job, LRS_ERROR_NOT_FOUND, "stackexchange: no question %" G_GINT64_FORMAT " on %s",
		                    d->question_id, d->site);
		return;
	}
	d->question = json_object_ref(json_array_get_object_element(items, 0));
	fetch_answers(job);
}

static void
fetch_question(
	LrsReaderJob  *job
){
	SeData *d = job->data;
	g_autofree gchar *key = key_param(job->config);
	g_autofree gchar *url = g_strdup_printf("%s/questions/%" G_GINT64_FORMAT "?site=%s&filter=withbody%s",
	                                        lrs_config_get_string(job->config, "reader.stackexchange_api"),
	                                        d->question_id, d->site, key);

	lrs_reader_job_fetch(job, url, "application/json", on_question);
}

/* An /a/ID link: which question the answer belongs to. */
static void
on_answer_lookup(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	SeData *d = job->data;
	g_autoptr(JsonNode) root = NULL;
	JsonArray *items;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the answer", error);
		return;
	}
	items = api_items(job, body, &root);
	if (items == NULL)
		return;
	if (json_array_get_length(items) == 0) {
		lrs_reader_job_fail(job, LRS_ERROR_NOT_FOUND, "stackexchange: no such answer on %s", d->site);
		return;
	}
	d->question_id = json_object_get_int_member_with_default(json_array_get_object_element(items, 0),
	                                                         "question_id", 0);
	fetch_question(job);
}

static void
stackexchange_start(
	LrsReaderJob  *job
){
	SeData *d = g_new0(SeData, 1);
	gboolean is_answer = FALSE;
	gint64 id;

	job->data = d;
	job->data_free = se_data_free;
	(void)site_for(g_uri_get_host(job->uri), &d->site, &d->site_name);
	id = post_id(job->uri, &is_answer);
	if (is_answer) {
		g_autofree gchar *key = key_param(job->config);
		g_autofree gchar *url = g_strdup_printf("%s/answers/%" G_GINT64_FORMAT "?site=%s%s",
		                                        lrs_config_get_string(job->config, "reader.stackexchange_api"),
		                                        id, d->site, key);

		lrs_reader_job_fetch(job, url, "application/json", on_answer_lookup);
		return;
	}
	d->question_id = id;
	fetch_question(job);
}

const LrsReaderAdapter lrs_reader_adapter_stackexchange = {
	"stackexchange",
	"Stack Overflow, Super User, Server Fault, Ask Ubuntu and every *.stackexchange.com site (API)",
	stackexchange_match,
	stackexchange_start,
};
