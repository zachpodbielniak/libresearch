/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader-forge.c - READMEs and issues on GitHub, GitLab and Forgejo */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "core/lrs-url.h"
#include "core/lrs-text.h"

#include <string.h>

/*
 * Three forge flavours, each through its own REST API:
 *
 *   GitHub   github.com                      reader.github_api
 *   GitLab   gitlab.com, "gitlab=" sites      ORIGIN/api/v4
 *   Forgejo  codeberg.org, "forgejo=" sites   ORIGIN/api/v1 (Gitea too)
 *
 * A repository page becomes a "readme" record: the repository's facts
 * (description, stars, forks, language, licence, topics) and its README
 * read as Markdown, with relative images resolved against the raw files
 * of the default branch. An issue, pull request or merge request page
 * becomes an "issue" record: its "thread" holds the opening post and the
 * comments, oldest first, at most reader.issue_comments (system notes
 * left out).
 *
 * Unauthenticated, GitHub allows 60 API requests an hour per address; a
 * read takes two.
 */

typedef enum
{
	FORGE_GITHUB,
	FORGE_GITLAB,
	FORGE_FORGEJO
} ForgeFlavour;

typedef struct
{
	ForgeFlavour   flavour;
	gchar         *api;          /* the API base */
	gchar         *project;      /* "owner/repo" (GitLab: the full path) */
	gchar         *project_enc;  /* the same, percent-encoded as one segment */
	gint64         number;       /* issue or merge request; 0 for the repository */
	gboolean       merge;        /* a GitLab merge request */
	JsonObject    *repo;         /* the repository's API object */
	JsonObject    *issue;        /* the issue's API object */
	gchar         *branch;
} ForgeData;

static void
forge_data_free(
	gpointer  data
){
	ForgeData *d = data;

	g_free(d->api);
	g_free(d->project);
	g_free(d->project_enc);
	g_free(d->branch);
	g_clear_pointer(&d->repo, json_object_unref);
	g_clear_pointer(&d->issue, json_object_unref);
	g_free(d);
}

/* first path segments that are site pages, not owners */
static const gchar * const reserved[] = {
	"orgs", "settings", "marketplace", "topics", "explore", "features", "sponsors", "about", "pricing",
	"login", "search", "notifications", "collections", "trending", "users", "help", "dashboard", "-",
	"api", "user", "admin", "repo", "assets", NULL
};

/* Splits @uri's path; NULL unless it names at least owner/repo. */
static GStrv
segments(
	GUri  *uri
){
	g_auto(GStrv) raw = g_strsplit(g_uri_get_path(uri), "/", -1);
	GStrvBuilder *builder = g_strv_builder_new();
	GStrv out;
	guint i;

	for (i = 0; raw[i] != NULL; i++) {
		if (raw[i][0] != '\0')
			g_strv_builder_add(builder, raw[i]);
	}
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	if (g_strv_length(out) < 2 || g_strv_contains((const gchar * const *)reserved, out[0])) {
		g_strfreev(out);
		return NULL;
	}
	return out;
}

static gint64
parse_number(
	const gchar  *text
){
	gchar *end = NULL;
	gint64 n;

	if (text == NULL)
		return 0;
	n = g_ascii_strtoll(text, &end, 10);
	return end != text && *end == '\0' && n > 0 ? n : 0;
}

/* Which flavour serves @host, or -1. */
static gint
flavour_of(
	LrsConfig    *config,
	const gchar  *host
){
	if (g_strcmp0(host, "github.com") == 0 || g_strcmp0(host, "www.github.com") == 0)
		return FORGE_GITHUB;
	if (g_strcmp0(host, "gitlab.com") == 0 || lrs_reader_site_match(config, "gitlab", host, NULL))
		return FORGE_GITLAB;
	if (g_strcmp0(host, "codeberg.org") == 0 || lrs_reader_site_match(config, "forgejo", host, NULL))
		return FORGE_FORGEJO;
	return -1;
}

/* Fills @d from @uri; FALSE when the page is neither a repository's own
 * page nor an issue the adapter reads. Its files, wiki, commits and lists
 * are other pages: the README must not stand in for them. */
static gboolean
parse_target(
	LrsConfig  *config,
	GUri       *uri,
	ForgeData  *d
){
	g_auto(GStrv) segs = segments(uri);
	gint flavour = flavour_of(config, g_uri_get_host(uri));
	guint n;
	guint i;

	if (segs == NULL || flavour < 0)
		return FALSE;
	n = g_strv_length(segs);
	d->flavour = (ForgeFlavour)flavour;
	if (d->flavour == FORGE_GITLAB) {
		/* the project path runs up to "/-/" */
		GString *path = g_string_new(NULL);

		for (i = 0; i < n && strcmp(segs[i], "-") != 0; i++)
			g_string_append_printf(path, "%s%s", path->len > 0 ? "/" : "", segs[i]);
		d->project = g_string_free(path, FALSE);
		/* segs[i] is "-": what follows names the page */
		if (i < n) {
			const gchar *what = i + 1 < n ? segs[i + 1] : NULL;
			const gchar *number = i + 2 < n ? segs[i + 2] : NULL;

			if (what == NULL || (strcmp(what, "issues") != 0 && strcmp(what, "merge_requests") != 0))
				return FALSE;
			d->number = parse_number(number);
			d->merge = strcmp(what, "merge_requests") == 0;
			if (d->number == 0)
				return FALSE;
		}
		if (strchr(d->project, '/') == NULL)
			return FALSE;
	} else {
		d->project = g_strdup_printf("%s/%s", segs[0], segs[1]);
		if (n > 2) {
			if (n < 4 || (strcmp(segs[2], "issues") != 0 && strcmp(segs[2], "pull") != 0 &&
			              strcmp(segs[2], "pulls") != 0))
				return FALSE;
			d->number = parse_number(segs[3]);
			if (d->number == 0)
				return FALSE;
		}
	}
	if (g_str_has_suffix(d->project, ".git"))
		d->project[strlen(d->project) - 4] = '\0';
	d->project_enc = g_uri_escape_string(d->project, NULL, FALSE);
	return TRUE;
}

static gboolean
forge_match(
	LrsConfig  *config,
	GUri       *uri
){
	ForgeData d = { 0 };
	gboolean ok = parse_target(config, uri, &d);

	g_free(d.project);
	g_free(d.project_enc);
	return ok;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static JsonObject *
member_object(
	JsonObject   *o,
	const gchar  *name
){
	if (o == NULL || !json_object_has_member(o, name) || !JSON_NODE_HOLDS_OBJECT(json_object_get_member(o, name)))
		return NULL;
	return json_object_get_object_member(o, name);
}

static JsonArray *
member_array(
	JsonObject   *o,
	const gchar  *name
){
	if (o == NULL || !json_object_has_member(o, name) || !JSON_NODE_HOLDS_ARRAY(json_object_get_member(o, name)))
		return NULL;
	return json_object_get_array_member(o, name);
}

static gint64
member_int(
	JsonObject   *o,
	const gchar  *name
){
	JsonNode *node;

	if (o == NULL || !json_object_has_member(o, name))
		return -1;
	node = json_object_get_member(o, name);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
		return -1;
	return json_node_get_int(node);
}

/* The login of a user object member ("user", "author", "owner"). */
static const gchar *
login_of(
	JsonObject   *o,
	const gchar  *member
){
	JsonObject *user = member_object(o, member);
	const gchar *login = lrs_reader_json_string(user, "login");

	return login != NULL ? login : lrs_reader_json_string(user, "username");
}

/* Parses a JSON body that must be an object; fails the job otherwise. */
static JsonObject *
object_body(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *what
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonNode) root = lrs_reader_parse_json(body, &error);

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
		lrs_reader_job_fail(job, LRS_ERROR_PARSE, "forge: %s: %s", what,
		                    error != NULL ? error->message : "not an object");
		return NULL;
	}
	return json_object_ref(json_node_get_object(root));
}

static const gchar *
site_name(
	ForgeData  *d
){
	switch (d->flavour) {
	case FORGE_GITHUB:
		return "GitHub";
	case FORGE_GITLAB:
		return "GitLab";
	case FORGE_FORGEJO:
	default:
		return "Forgejo";
	}
}

/* ------------------------------------------------------------------------ */
/* Issues                                                                   */
/* ------------------------------------------------------------------------ */

static void
on_comments(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	ForgeData *d = job->data;
	g_autoptr(GError) parse_error = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(JsonArray) post_blocks = json_array_new();
	JsonArray *comments = json_array_new();
	JsonArray *labels = member_array(d->issue, "labels");
	JsonObject *page;
	JsonObject *thread;
	JsonObject *post;
	JsonObject *facts;
	g_autoptr(GString) label_text = g_string_new(NULL);
	const gchar *text = d->flavour == FORGE_GITLAB ? lrs_reader_json_string(d->issue, "description")
	                                               : lrs_reader_json_string(d->issue, "body");
	guint max = (guint)lrs_config_get_int(job->config, "reader.issue_comments");
	gboolean is_pull = d->merge || member_object(d->issue, "pull_request") != NULL ||
	                   strstr(g_uri_get_path(job->uri), "/pull") != NULL;
	guint i;

	(void)content_type;
	(void)final_url;
	/* comments are optional: a failed list still gives the issue */
	if (body != NULL)
		root = lrs_reader_parse_json(body, &parse_error);
	(void)error;
	if (root != NULL && JSON_NODE_HOLDS_ARRAY(root)) {
		JsonArray *items = json_node_get_array(root);

		for (i = 0; i < json_array_get_length(items) && json_array_get_length(comments) < max; i++) {
			JsonObject *item = json_array_get_object_element(items, i);
			JsonObject *comment;
			JsonArray *blocks;

			if (item == NULL || json_object_get_boolean_member_with_default(item, "system", FALSE))
				continue;
			comment = json_object_new();
			blocks = json_array_new();
			lrs_reader_set_string(comment, "author", d->flavour == FORGE_GITLAB ? login_of(item, "author")
			                                                                    : login_of(item, "user"));
			lrs_reader_set_string(comment, "published", lrs_reader_json_string(item, "created_at"));
			json_object_set_int_member(comment, "depth", 0);
			json_object_set_null_member(comment, "score");
			lrs_reader_blocks_from_markdown(blocks, lrs_reader_json_string(item, "body"), job->url,
			                                job->url, NULL);
			json_object_set_array_member(comment, "blocks", blocks);
			json_array_add_object_element(comments, comment);
		}
	}

	page = lrs_reader_page_new("issue", job->adapter->id, site_name(d), job->url);
	lrs_reader_set_string(page, "title", lrs_reader_json_string(d->issue, "title"));
	lrs_reader_set_string(page, "author", d->flavour == FORGE_GITLAB ? login_of(d->issue, "author")
	                                                                 : login_of(d->issue, "user"));
	lrs_reader_set_string(page, "published", lrs_reader_json_string(d->issue, "created_at"));
	lrs_reader_set_string(page, "updated", lrs_reader_json_string(d->issue, "updated_at"));
	facts = json_object_get_object_member(page, "facts");
	json_object_set_string_member(facts, "repository", d->project);
	json_object_set_string_member(facts, "type", is_pull ? (d->merge ? "merge request" : "pull request") : "issue");
	json_object_set_int_member(facts, "number", d->number);
	if (lrs_reader_json_string(d->issue, "state") != NULL)
		json_object_set_string_member(facts, "state", lrs_reader_json_string(d->issue, "state"));
	for (i = 0; labels != NULL && i < json_array_get_length(labels); i++) {
		JsonNode *label = json_array_get_element(labels, i);
		const gchar *name = JSON_NODE_HOLDS_OBJECT(label) ? lrs_reader_json_string(json_node_get_object(label), "name")
		                  : (JSON_NODE_HOLDS_VALUE(label) && json_node_get_value_type(label) == G_TYPE_STRING
		                     ? json_node_get_string(label) : NULL);

		if (name != NULL)
			g_string_append_printf(label_text, "%s%s", label_text->len > 0 ? ", " : "", name);
	}
	if (label_text->len > 0)
		json_object_set_string_member(facts, "labels", label_text->str);
	json_object_set_int_member(facts, "comments", json_array_get_length(comments));

	/* the opening post: the page body and the thread's first entry */
	lrs_reader_blocks_from_markdown(post_blocks, text, job->url, job->url, NULL);
	post = json_object_new();
	lrs_reader_set_string(post, "author", lrs_reader_json_string(page, "author"));
	lrs_reader_set_string(post, "published", lrs_reader_json_string(page, "published"));
	json_object_set_null_member(post, "score");
	json_object_set_array_member(post, "blocks", json_array_ref(post_blocks));
	thread = json_object_new();
	json_object_set_object_member(thread, "post", post);
	json_object_set_array_member(thread, "comments", comments);
	lrs_reader_page_set_body(page, post_blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	json_object_set_object_member(page, "thread", thread);
	lrs_reader_job_return(job, page);
}

static void
on_issue(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	ForgeData *d = job->data;
	g_autofree gchar *url = NULL;
	guint per_page = (guint)CLAMP(lrs_config_get_int(job->config, "reader.issue_comments"), 1, 100);

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the issue", error);
		return;
	}
	d->issue = object_body(job, body, "the issue");
	if (d->issue == NULL)
		return;
	switch (d->flavour) {
	case FORGE_GITHUB:
		url = g_strdup_printf("%s/repos/%s/issues/%" G_GINT64_FORMAT "/comments?per_page=%u", d->api, d->project,
		                      d->number, per_page);
		break;
	case FORGE_GITLAB:
		url = g_strdup_printf("%s/projects/%s/%s/%" G_GINT64_FORMAT "/notes?sort=asc&order_by=created_at&per_page=%u",
		                      d->api, d->project_enc, d->merge ? "merge_requests" : "issues", d->number, per_page);
		break;
	case FORGE_FORGEJO:
	default:
		url = g_strdup_printf("%s/repos/%s/issues/%" G_GINT64_FORMAT "/comments?limit=%u", d->api, d->project,
		                      d->number, per_page);
		break;
	}
	lrs_reader_job_fetch(job, url, "application/json", on_comments);
}

/* ------------------------------------------------------------------------ */
/* Repositories                                                             */
/* ------------------------------------------------------------------------ */

/* The record for the repository, with @readme (Markdown) as its body. */
static void
return_readme(
	LrsReaderJob  *job,
	const gchar   *readme,
	const gchar   *readme_dir
){
	ForgeData *d = job->data;
	g_autoptr(JsonArray) blocks = json_array_new();
	g_autofree gchar *origin = lrs_reader_origin(job->uri);
	g_autofree gchar *raw_base = NULL;
	g_autofree gchar *link_root = NULL;
	g_autofree gchar *link_base = NULL;
	JsonObject *page = lrs_reader_page_new("readme", job->adapter->id, site_name(d), job->url);
	JsonObject *facts = json_object_get_object_member(page, "facts");
	JsonObject *license = member_object(d->repo, "license");
	JsonArray *topics = member_array(d->repo, "topics");
	g_autoptr(GString) topic_text = g_string_new(NULL);
	const gchar *description = lrs_reader_json_string(d->repo, "description");
	gint64 stars;
	gint64 forks;
	guint i;

	/* a README's relative images are the raw files of the branch, its
	 * relative links the forge's pages about them */
	switch (d->flavour) {
	case FORGE_GITHUB:
		raw_base = g_strdup_printf("https://raw.githubusercontent.com/%s/%s/%s", d->project,
		                           d->branch != NULL ? d->branch : "HEAD", readme_dir != NULL ? readme_dir : "");
		link_root = g_strdup_printf("%s/%s/blob/%s/", origin, d->project, d->branch != NULL ? d->branch : "HEAD");
		break;
	case FORGE_GITLAB:
		raw_base = g_strdup_printf("%s/%s/-/raw/%s/%s", origin, d->project, d->branch != NULL ? d->branch : "HEAD",
		                           readme_dir != NULL ? readme_dir : "");
		link_root = g_strdup_printf("%s/%s/-/blob/%s/", origin, d->project, d->branch != NULL ? d->branch : "HEAD");
		break;
	case FORGE_FORGEJO:
	default:
		raw_base = g_strdup_printf("%s/%s/raw/branch/%s/%s", origin, d->project,
		                           d->branch != NULL ? d->branch : "main", readme_dir != NULL ? readme_dir : "");
		link_root = g_strdup_printf("%s/%s/src/branch/%s/", origin, d->project,
		                            d->branch != NULL ? d->branch : "main");
		break;
	}
	link_base = g_strconcat(link_root, readme_dir, NULL);
	lrs_reader_set_string(page, "title", d->project);
	lrs_reader_set_string(page, "summary", description);
	lrs_reader_set_string(page, "author", d->flavour == FORGE_GITHUB || d->flavour == FORGE_FORGEJO
	                      ? login_of(d->repo, "owner") : lrs_reader_json_string(member_object(d->repo, "namespace"), "name"));
	lrs_reader_set_string(page, "updated", lrs_reader_json_string(d->repo, "pushed_at") != NULL
	                      ? lrs_reader_json_string(d->repo, "pushed_at")
	                      : lrs_reader_json_string(d->repo, "last_activity_at") != NULL
	                        ? lrs_reader_json_string(d->repo, "last_activity_at")
	                        : lrs_reader_json_string(d->repo, "updated_at"));
	lrs_reader_set_string(page, "published", lrs_reader_json_string(d->repo, "created_at"));

	json_object_set_string_member(facts, "repository", d->project);
	if (description != NULL)
		json_object_set_string_member(facts, "description", description);
	stars = member_int(d->repo, "stargazers_count");
	if (stars < 0)
		stars = member_int(d->repo, "star_count");
	if (stars < 0)
		stars = member_int(d->repo, "stars_count");
	if (stars >= 0)
		json_object_set_int_member(facts, "stars", stars);
	forks = member_int(d->repo, "forks_count");
	if (forks >= 0)
		json_object_set_int_member(facts, "forks", forks);
	if (lrs_reader_json_string(d->repo, "language") != NULL && lrs_reader_json_string(d->repo, "language")[0] != '\0')
		json_object_set_string_member(facts, "language", lrs_reader_json_string(d->repo, "language"));
	if (license != NULL && (lrs_reader_json_string(license, "spdx_id") != NULL ||
	                        lrs_reader_json_string(license, "name") != NULL)) {
		const gchar *spdx = lrs_reader_json_string(license, "spdx_id");

		json_object_set_string_member(facts, "license", spdx != NULL && strcmp(spdx, "NOASSERTION") != 0
		                              ? spdx : lrs_reader_json_string(license, "name"));
		lrs_reader_set_string(page, "license", json_object_get_string_member(facts, "license"));
	}
	for (i = 0; topics != NULL && i < json_array_get_length(topics); i++) {
		JsonNode *t = json_array_get_element(topics, i);

		if (JSON_NODE_HOLDS_VALUE(t) && json_node_get_value_type(t) == G_TYPE_STRING)
			g_string_append_printf(topic_text, "%s%s", topic_text->len > 0 ? ", " : "", json_node_get_string(t));
	}
	if (topic_text->len > 0)
		json_object_set_string_member(facts, "topics", topic_text->str);
	if (d->branch != NULL)
		json_object_set_string_member(facts, "default_branch", d->branch);
	if (json_object_has_member(d->repo, "archived") &&
	    json_object_get_boolean_member_with_default(d->repo, "archived", FALSE))
		json_object_set_boolean_member(facts, "archived", TRUE);

	lrs_reader_blocks_from_markdown(blocks, readme, raw_base, link_base, link_root);
	lrs_reader_page_set_body(page, blocks, (guint)lrs_config_get_int(job->config, "reader.max_blocks"));
	lrs_reader_job_return(job, page);
}

/* The directory part of a README path, with a trailing slash ("" at the top). */
static gchar *
dir_of(
	const gchar  *path
){
	const gchar *slash = path != NULL ? strrchr(path, '/') : NULL;

	return slash != NULL ? g_strndup(path, (gsize)(slash - path + 1)) : g_strdup("");
}

static void
on_github_readme(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	g_autoptr(JsonObject) readme = NULL;
	g_autofree guchar *decoded = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *dir = NULL;
	gsize length = 0;

	(void)content_type;
	(void)final_url;
	(void)error;
	/* no README is not an error: the repository's facts remain */
	if (body == NULL) {
		return_readme(job, NULL, NULL);
		return;
	}
	readme = object_body(job, body, "the README");
	if (readme == NULL)
		return;
	if (lrs_reader_json_string(readme, "content") != NULL)
		decoded = g_base64_decode(lrs_reader_json_string(readme, "content"), &length);
	text = decoded != NULL ? g_utf8_make_valid((const gchar *)decoded, (gssize)length) : NULL;
	dir = dir_of(lrs_reader_json_string(readme, "path"));
	return_readme(job, text, dir);
}

static void
on_raw_readme(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	g_autofree gchar *text = NULL;
	const gchar *data;
	gsize length;

	(void)content_type;
	(void)final_url;
	(void)error;
	if (body != NULL) {
		data = g_bytes_get_data(body, &length);
		text = g_utf8_make_valid(data, (gssize)length);
	}
	return_readme(job, text, NULL);
}

/* Forgejo: the README among the top-level files. */
static void
on_forgejo_contents(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	ForgeData *d = job->data;
	g_autoptr(JsonNode) root = NULL;
	const gchar *readme = NULL;
	guint i;

	(void)content_type;
	(void)final_url;
	(void)error;
	if (body != NULL)
		root = lrs_reader_parse_json(body, NULL);
	if (root != NULL && JSON_NODE_HOLDS_ARRAY(root)) {
		JsonArray *files = json_node_get_array(root);

		for (i = 0; i < json_array_get_length(files) && readme == NULL; i++) {
			JsonObject *file = json_array_get_object_element(files, i);
			const gchar *name = lrs_reader_json_string(file, "name");

			if (name != NULL && g_ascii_strncasecmp(name, "readme", 6) == 0 &&
			    g_strcmp0(lrs_reader_json_string(file, "type"), "file") == 0)
				readme = lrs_reader_json_string(file, "path");
		}
	}
	if (readme == NULL) {
		return_readme(job, NULL, NULL);
		return;
	}
	{
		g_autofree gchar *path = g_uri_escape_string(readme, "/", FALSE);
		g_autofree gchar *url = g_strdup_printf("%s/repos/%s/raw/%s?ref=%s", d->api, d->project, path,
		                                        d->branch != NULL ? d->branch : "");

		lrs_reader_job_fetch(job, url, NULL, on_raw_readme);
	}
}

static void
on_repo(
	LrsReaderJob  *job,
	GBytes        *body,
	const gchar   *content_type,
	const gchar   *final_url,
	const GError  *error
){
	ForgeData *d = job->data;
	g_autofree gchar *url = NULL;

	(void)content_type;
	(void)final_url;
	if (body == NULL) {
		lrs_reader_job_fail_fetch(job, "the repository", error);
		return;
	}
	d->repo = object_body(job, body, "the repository");
	if (d->repo == NULL)
		return;
	d->branch = g_strdup(lrs_reader_json_string(d->repo, "default_branch"));
	switch (d->flavour) {
	case FORGE_GITHUB:
		url = g_strdup_printf("%s/repos/%s/readme", d->api, d->project);
		lrs_reader_job_fetch(job, url, "application/vnd.github+json", on_github_readme);
		break;
	case FORGE_GITLAB: {
		/* readme_url: ORIGIN/PATH/-/blob/BRANCH/FILE */
		const gchar *readme_url = lrs_reader_json_string(d->repo, "readme_url");
		g_autofree gchar *marker = g_strdup_printf("/-/blob/%s/", d->branch != NULL ? d->branch : "");
		const gchar *file = readme_url != NULL ? strstr(readme_url, marker) : NULL;
		g_autofree gchar *file_enc = NULL;

		if (file == NULL) {
			return_readme(job, NULL, NULL);
			return;
		}
		file_enc = g_uri_escape_string(file + strlen(marker), NULL, FALSE);
		url = g_strdup_printf("%s/projects/%s/repository/files/%s/raw?ref=%s", d->api, d->project_enc, file_enc,
		                      d->branch);
		lrs_reader_job_fetch(job, url, NULL, on_raw_readme);
		break;
	}
	case FORGE_FORGEJO:
	default:
		url = g_strdup_printf("%s/repos/%s/contents?ref=%s", d->api, d->project, d->branch != NULL ? d->branch : "");
		lrs_reader_job_fetch(job, url, "application/json", on_forgejo_contents);
		break;
	}
}

static void
forge_start(
	LrsReaderJob  *job
){
	ForgeData *d = g_new0(ForgeData, 1);
	g_autofree gchar *origin = lrs_reader_origin(job->uri);
	g_autofree gchar *url = NULL;

	job->data = d;
	job->data_free = forge_data_free;
	(void)parse_target(job->config, job->uri, d);
	switch (d->flavour) {
	case FORGE_GITHUB:
		d->api = g_strdup(lrs_config_get_string(job->config, "reader.github_api"));
		break;
	case FORGE_GITLAB:
		d->api = g_strdup_printf("%s/api/v4", origin);
		break;
	case FORGE_FORGEJO:
	default:
		d->api = g_strdup_printf("%s/api/v1", origin);
		break;
	}
	if (d->number > 0) {
		if (d->flavour == FORGE_GITLAB)
			url = g_strdup_printf("%s/projects/%s/%s/%" G_GINT64_FORMAT, d->api, d->project_enc,
			                      d->merge ? "merge_requests" : "issues", d->number);
		else
			url = g_strdup_printf("%s/repos/%s/issues/%" G_GINT64_FORMAT, d->api, d->project, d->number);
		lrs_reader_job_fetch(job, url, "application/json", on_issue);
		return;
	}
	if (d->flavour == FORGE_GITLAB)
		url = g_strdup_printf("%s/projects/%s", d->api, d->project_enc);
	else
		url = g_strdup_printf("%s/repos/%s", d->api, d->project);
	lrs_reader_job_fetch(job, url, "application/json", on_repo);
}

const LrsReaderAdapter lrs_reader_adapter_forge = {
	"forge",
	"READMEs, issues and pull/merge requests on GitHub, GitLab and Forgejo/Gitea (Codeberg) through their APIs",
	forge_match,
	forge_start,
};
