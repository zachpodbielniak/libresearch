/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lrs-reader.c - reading well-known pages into page_content records */

#include "lrs-error.h"
#include "reader/lrs-reader-private.h"
#include "config/lrs-config.h"
#include "cache/lrs-cache.h"
#include "core/lrs-context.h"
#include "core/lrs-url.h"
#include "net/lrs-safe-fetch.h"
#include "extract/lrs-extractor.h"

#include <string.h>

/*
 * The reader turns a page of a known, standardised site into one record
 * (see docs/reader.org for its fields), so every surface can show it the
 * same way and queries can pick it apart:
 *
 * 1. lrs_reader_match() picks the first enabled adapter (reader.adapters)
 *    whose match() accepts the URL. With %LRS_READER_FLAG_ANY_PAGE the
 *    generic adapter takes the rest.
 * 2. A record cached under the adapter and URL (namespace "reader",
 *    reader.cache_ttl) is returned as is.
 * 3. Otherwise the adapter's start() runs. It fetches through
 *    lrs_reader_job_fetch(), which is the SSRF guard (safe_fetch.*) with
 *    the reader's identifying User-Agent, so a result URL or an API URL
 *    built from it can never reach the local network.
 * 4. The whole read has one deadline, reader.timeout_ms; past it the job
 *    is cancelled and fails with %LRS_ERROR_TIMEOUT.
 * 5. The record is cached and its text is announced with the context's
 *    page-read signal, so the personal index saves it like a fetched page.
 *
 * Public instances read only when reader.allow_public is set.
 */

G_DEFINE_FLAGS_TYPE(LrsReaderFlags, lrs_reader_flags,
	G_DEFINE_ENUM_VALUE(LRS_READER_FLAG_NONE, "none"),
	G_DEFINE_ENUM_VALUE(LRS_READER_FLAG_ANY_PAGE, "any-page"),
	G_DEFINE_ENUM_VALUE(LRS_READER_FLAG_NO_CACHE, "no-cache"))

/* part of every cache key: raised when records gain something, so older
 * cached ones are read again (2: links in blocks) */
#define READER_CACHE_REVISION "2"

#define READER_USER_AGENT "libresearch/" LRS_VERSION_STRING \
	" (reader; +https://git.podbielniak.com/zachpodbielniak/libresearch)"

/* every site adapter, in match order; the generic one is not listed */
static const LrsReaderAdapter * const adapters[] = {
	&lrs_reader_adapter_mediawiki,
	&lrs_reader_adapter_stackexchange,
	&lrs_reader_adapter_forge,
	&lrs_reader_adapter_arxiv,
	&lrs_reader_adapter_man7,
	&lrs_reader_adapter_mdn,
	&lrs_reader_adapter_reddit,
	&lrs_reader_adapter_recipe,
};

/* ------------------------------------------------------------------------ */
/* Matching                                                                 */
/* ------------------------------------------------------------------------ */

/**
 * lrs_reader_host_in:
 * @host: (nullable): a lowercased host
 * @domains: (array zero-terminated=1): domains; each matches itself and
 *   its subdomains
 *
 * Returns: %TRUE when @host is one of @domains or under one
 */
gboolean
lrs_reader_host_in(
	const gchar          *host,
	const gchar * const  *domains
){
	guint i;

	for (i = 0; host != NULL && domains != NULL && domains[i] != NULL; i++) {
		if (lrs_url_host_matches(host, domains[i]))
			return TRUE;
	}
	return FALSE;
}

/**
 * lrs_reader_config_host_in:
 * @config: the configuration
 * @key: a list key, such as "reader.recipe_hosts"
 * @host: (nullable): a lowercased host
 *
 * Returns: %TRUE when @host is in the list @key names, or under an entry
 */
gboolean
lrs_reader_config_host_in(
	LrsConfig    *config,
	const gchar  *key,
	const gchar  *host
){
	const gchar * const *hosts = lrs_config_get_strv(config, key);

	return lrs_reader_host_in(host, hosts);
}

/**
 * lrs_reader_site_match:
 * @config: the configuration
 * @adapter: an adapter id, or a flavour ("gitlab", "forgejo")
 * @host: (nullable): a lowercased host
 * @out_path: (out) (optional) (transfer full) (nullable): what the entry
 *   gives after the host ("/w/api.php"), %NULL for nothing
 *
 * Looks @host up in reader.sites ("ADAPTER=HOST[PATH]" entries).
 *
 * Returns: %TRUE when an entry for @adapter names @host or a parent of it
 */
gboolean
lrs_reader_site_match(
	LrsConfig    *config,
	const gchar  *adapter,
	const gchar  *host,
	gchar       **out_path
){
	const gchar * const *sites = lrs_config_get_strv(config, "reader.sites");
	gsize prefix = strlen(adapter);
	guint i;

	if (out_path != NULL)
		*out_path = NULL;
	for (i = 0; host != NULL && sites != NULL && sites[i] != NULL; i++) {
		const gchar *entry = sites[i];
		g_autofree gchar *site_host = NULL;
		const gchar *slash;

		if (strncmp(entry, adapter, prefix) != 0 || entry[prefix] != '=')
			continue;
		entry += prefix + 1;
		slash = strchr(entry, '/');
		site_host = slash != NULL ? g_strndup(entry, (gsize)(slash - entry)) : g_strdup(entry);
		if (!lrs_url_host_matches(host, site_host))
			continue;
		if (out_path != NULL && slash != NULL && slash[1] != '\0')
			*out_path = g_strdup(slash);
		return TRUE;
	}
	return FALSE;
}

/**
 * lrs_reader_origin:
 * @uri: a page
 *
 * Returns: (transfer full): "scheme://host[:port]" of @uri, without the
 *   scheme's own port
 */
gchar *
lrs_reader_origin(
	GUri  *uri
){
	gint port = g_uri_get_port(uri);

	/* parsing fills in the default port */
	if (port > 0 && port != (g_strcmp0(g_uri_get_scheme(uri), "https") == 0 ? 443 : 80))
		return g_strdup_printf("%s://%s:%d", g_uri_get_scheme(uri), g_uri_get_host(uri), g_uri_get_port(uri));
	return g_strdup_printf("%s://%s", g_uri_get_scheme(uri), g_uri_get_host(uri));
}

static gboolean
adapter_enabled(
	LrsConfig               *config,
	const LrsReaderAdapter  *adapter
){
	const gchar * const *enabled = lrs_config_get_strv(config, "reader.adapters");

	return enabled != NULL && g_strv_contains(enabled, adapter->id);
}

static const LrsReaderAdapter *
find_adapter(
	LrsConfig    *config,
	GUri         *uri,
	gboolean      any_page
){
	guint i;

	if (uri == NULL || g_uri_get_host(uri) == NULL ||
	    (g_strcmp0(g_uri_get_scheme(uri), "http") != 0 && g_strcmp0(g_uri_get_scheme(uri), "https") != 0))
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(adapters); i++) {
		if (adapter_enabled(config, adapters[i]) && adapters[i]->match(config, uri))
			return adapters[i];
	}
	return any_page ? &lrs_reader_adapter_generic : NULL;
}

static GUri *
parse_uri(
	const gchar  *url
){
	g_autoptr(GUri) parsed = NULL;
	g_autofree gchar *host = NULL;

	if (url == NULL)
		return NULL;
	parsed = g_uri_parse(url, G_URI_FLAGS_ENCODED | G_URI_FLAGS_SCHEME_NORMALIZE, NULL);
	if (parsed == NULL || g_uri_get_host(parsed) == NULL)
		return NULL;
	/* adapters compare lowercased hosts */
	host = g_ascii_strdown(g_uri_get_host(parsed), -1);
	return g_uri_build(G_URI_FLAGS_ENCODED, g_uri_get_scheme(parsed), NULL, host, g_uri_get_port(parsed),
	                   g_uri_get_path(parsed), g_uri_get_query(parsed), g_uri_get_fragment(parsed));
}

/**
 * lrs_reader_match:
 * @config: the configuration
 * @url: (nullable): a page
 *
 * Which site adapter would read @url, without any network access.
 *
 * Returns: (transfer none) (nullable): the adapter's id ("mediawiki",
 *   "stackexchange", ...), or %NULL when no enabled adapter knows the
 *   page or the reader is off
 */
const gchar *
lrs_reader_match(
	LrsConfig    *config,
	const gchar  *url
){
	g_autoptr(GUri) uri = NULL;
	const LrsReaderAdapter *adapter;

	g_return_val_if_fail(config != NULL, NULL);
	if (!lrs_config_get_bool(config, "reader.enabled"))
		return NULL;
	uri = parse_uri(url);
	adapter = find_adapter(config, uri, FALSE);
	return adapter != NULL ? adapter->id : NULL;
}

/**
 * lrs_reader_can_read:
 * @config: the configuration
 * @url: (nullable): a page
 *
 * Whether a site adapter knows @url and the reader may run on this
 * instance (reader.enabled, and reader.allow_public on a public one).
 * The "Reader" link on results uses this.
 *
 * Returns: %TRUE when lrs_reader_read_async() would read @url
 */
gboolean
lrs_reader_can_read(
	LrsConfig    *config,
	const gchar  *url
){
	g_return_val_if_fail(config != NULL, FALSE);
	if (lrs_config_get_bool(config, "server.public") && !lrs_config_get_bool(config, "reader.allow_public"))
		return FALSE;
	return lrs_reader_match(config, url) != NULL;
}

/**
 * lrs_reader_list_adapters:
 *
 * Returns: (transfer container) (element-type utf8): the ids of every
 *   adapter, site adapters in match order, then "generic"
 */
GPtrArray *
lrs_reader_list_adapters(void)
{
	GPtrArray *out = g_ptr_array_new();
	guint i;

	for (i = 0; i < G_N_ELEMENTS(adapters); i++)
		g_ptr_array_add(out, (gpointer)adapters[i]->id);
	g_ptr_array_add(out, (gpointer)lrs_reader_adapter_generic.id);
	return out;
}

/**
 * lrs_reader_adapter_describe:
 * @id: an adapter id
 *
 * Returns: (transfer none) (nullable): what the adapter reads, for help
 *   output; %NULL for an unknown id
 */
const gchar *
lrs_reader_adapter_describe(
	const gchar  *id
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(adapters); i++) {
		if (g_strcmp0(adapters[i]->id, id) == 0)
			return adapters[i]->description;
	}
	if (g_strcmp0(lrs_reader_adapter_generic.id, id) == 0)
		return lrs_reader_adapter_generic.description;
	return NULL;
}

/* ------------------------------------------------------------------------ */
/* Jobs                                                                     */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsReaderJob         job;
	GCancellable        *cancellable;   /* ours: cancelled by the caller's or the deadline */
	GCancellable        *outer;         /* nullable: the caller's */
	gulong               outer_handler;
	GSource             *deadline;
	gboolean             timed_out;
	gboolean             done;
} JobState;

typedef struct
{
	GTask               *task;       /* a reference: keeps the job's state alive */
	JobState            *state;
	LrsReaderFetchFunc   callback;
} FetchStep;

static void
job_state_free(
	gpointer  data
){
	JobState *s = data;

	if (s->deadline != NULL) {
		g_source_destroy(s->deadline);
		g_source_unref(s->deadline);
	}
	if (s->outer != NULL) {
		g_cancellable_disconnect(s->outer, s->outer_handler);
		g_object_unref(s->outer);
	}
	g_clear_object(&s->cancellable);
	if (s->job.data_free != NULL && s->job.data != NULL)
		s->job.data_free(s->job.data);
	g_free(s->job.url);
	g_clear_pointer(&s->job.uri, g_uri_unref);
	g_free(s);
}

static void
on_outer_cancelled(
	GCancellable  *outer,
	gpointer       user_data
){
	GCancellable *ours = user_data;

	(void)outer;
	g_cancellable_cancel(ours);
}

static gboolean
on_deadline(
	gpointer  user_data
){
	JobState *s = user_data;

	s->timed_out = TRUE;
	g_cancellable_cancel(s->cancellable);
	return G_SOURCE_REMOVE;
}

/* Ends the job's deadline and drops the task's reference once. */
static void
job_finish(
	JobState  *s
){
	GTask *task = s->job.task;

	s->done = TRUE;
	if (s->deadline != NULL) {
		g_source_destroy(s->deadline);
		g_clear_pointer(&s->deadline, g_source_unref);
	}
	s->job.task = NULL;
	g_object_unref(task);
}

static void
on_job_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	FetchStep *step = user_data;
	JobState *s = step->state;
	LrsReaderFetchFunc callback = step->callback;
	g_autoptr(GBytes) body = NULL;
	g_autofree gchar *content_type = NULL;
	g_autofree gchar *final_url = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	body = lrs_safe_fetch_finish(result, &content_type, &final_url, &error);
	if (s->done) {
		g_object_unref(step->task);
		g_free(step);
		return;
	}
	g_object_unref(step->task);
	g_free(step);
	if (body == NULL && s->timed_out) {
		lrs_reader_job_fail(&s->job, LRS_ERROR_TIMEOUT, "%s: no answer within reader.timeout_ms (%" G_GINT64_FORMAT " ms)",
		                    s->job.adapter->id, lrs_config_get_int(s->job.config, "reader.timeout_ms"));
		return;
	}
	if (body == NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		GTask *task = s->job.task;

		g_object_ref(task);
		job_finish(s);
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	callback(&s->job, body, content_type, final_url, error);
}

/**
 * lrs_reader_job_fetch:
 * @job: the job
 * @url: what to fetch
 * @accept: (nullable): the Accept header
 * @callback: continues the job with the body or the error
 *
 * Fetches @url through the SSRF guard (safe_fetch.*) with the reader's
 * User-Agent, under the job's deadline.
 */
void
lrs_reader_job_fetch(
	LrsReaderJob        *job,
	const gchar         *url,
	const gchar         *accept,
	LrsReaderFetchFunc   callback
){
	JobState *s = (JobState *)job;
	LrsSafeFetchOptions options = { 0 };
	const gchar *user_agent = lrs_config_get_string(job->config, "reader.user_agent");
	FetchStep *step = g_new0(FetchStep, 1);

	options.max_bytes = (gsize)lrs_config_get_int(job->config, "safe_fetch.max_bytes");
	options.timeout_ms = (guint)lrs_config_get_int(job->config, "safe_fetch.timeout_ms");
	options.max_redirects = (guint)lrs_config_get_int(job->config, "safe_fetch.max_redirects");
	/* never on a public instance: visitors would reach the local network */
	options.allow_private = lrs_config_get_bool(job->config, "safe_fetch.allow_private") &&
	                        !lrs_config_get_bool(job->config, "server.public");
	options.user_agent = user_agent != NULL && user_agent[0] != '\0' ? user_agent : READER_USER_AGENT;
	options.accept = accept;
	step->task = g_object_ref(job->task);
	step->state = s;
	step->callback = callback;
	lrs_safe_fetch_async(lrs_context_get_http_client(job->context), url, &options, s->cancellable,
	                     on_job_fetched, step);
}

/* The record's text for the page-read signal: what the personal index saves. */
static void
announce(
	LrsReaderJob  *job,
	JsonNode      *page
){
	JsonObject *o = json_node_get_object(page);
	g_autoptr(LrsExtractResult) extracted = lrs_extract_result_new(json_object_get_string_member(o, "url"));

	extracted->title = g_strdup(lrs_reader_json_string(o, "title"));
	extracted->description = g_strdup(lrs_reader_json_string(o, "summary"));
	extracted->text = lrs_reader_render_text(page);
	extracted->content_type = g_strdup("text/plain");
	extracted->length = g_utf8_strlen(extracted->text, -1);
	lrs_context_emit_page_read(job->context, extracted);
}

/**
 * lrs_reader_job_return:
 * @job: the job
 * @page: (transfer full): the record
 *
 * Completes the job with @page: caches it and announces its text.
 */
void
lrs_reader_job_return(
	LrsReaderJob  *job,
	JsonObject    *page
){
	JobState *s = (JobState *)job;
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	LrsCache *cache = lrs_context_get_cache(job->context);
	GTask *task = job->task;

	json_node_take_object(node, page);
	if (cache != NULL && lrs_config_get_int(job->config, "reader.cache_ttl") > 0) {
		g_autofree gchar *key = g_strconcat(READER_CACHE_REVISION " ", job->adapter->id, " ", job->url, NULL);
		gchar *text = json_to_string(node, FALSE);
		gsize length = strlen(text);
		g_autoptr(GBytes) bytes = g_bytes_new_take(text, length);

		(void)lrs_cache_store(cache, "reader", key, bytes, "application/json", NULL);
	}
	announce(job, node);
	g_object_ref(task);
	job_finish(s);
	g_task_return_pointer(task, g_steal_pointer(&node), (GDestroyNotify)json_node_unref);
	g_object_unref(task);
}

/**
 * lrs_reader_job_fail:
 * @job: the job
 * @code: an #LrsError code
 * @format: printf-style message
 * @...: arguments
 *
 * Completes the job with an error.
 */
void
lrs_reader_job_fail(
	LrsReaderJob  *job,
	gint           code,
	const gchar   *format,
	...
){
	JobState *s = (JobState *)job;
	GTask *task = job->task;
	g_autofree gchar *message = NULL;
	va_list args;

	va_start(args, format);
	message = g_strdup_vprintf(format, args);
	va_end(args);
	g_object_ref(task);
	job_finish(s);
	g_task_return_new_error(task, LRS_ERROR, code, "%s", message);
	g_object_unref(task);
}

/**
 * lrs_reader_job_fail_fetch:
 * @job: the job
 * @what: what was being fetched ("the question", "the README")
 * @error: why it failed
 *
 * Completes the job with a fetch error, keeping its code.
 */
void
lrs_reader_job_fail_fetch(
	LrsReaderJob  *job,
	const gchar   *what,
	const GError  *error
){
	gint code = error != NULL && error->domain == LRS_ERROR ? error->code : LRS_ERROR_NETWORK;

	lrs_reader_job_fail(job, code, "%s: %s: %s", job->adapter->id, what,
	                    error != NULL ? error->message : "failed");
}

/* ------------------------------------------------------------------------ */
/* Reading                                                                  */
/* ------------------------------------------------------------------------ */

/* A cached record of @adapter for @url, or NULL. */
static JsonNode *
from_cache(
	LrsContext              *context,
	LrsConfig               *config,
	const LrsReaderAdapter  *adapter,
	const gchar             *url
){
	LrsCache *cache = lrs_context_get_cache(context);
	g_autofree gchar *key = NULL;
	g_autoptr(GBytes) bytes = NULL;
	gint64 ttl = lrs_config_get_int(config, "reader.cache_ttl");

	if (cache == NULL || ttl <= 0)
		return NULL;
	key = g_strconcat(READER_CACHE_REVISION " ", adapter->id, " ", url, NULL);
	bytes = lrs_cache_lookup(cache, "reader", key, ttl, NULL);
	if (bytes == NULL)
		return NULL;
	return lrs_reader_parse_json(bytes, NULL);
}

/**
 * lrs_reader_read_async:
 * @context: the context
 * @url: the page
 * @flags: how to treat pages no site adapter knows, and the cache
 * @cancellable: (nullable): a #GCancellable
 * @callback: completion callback
 * @user_data: data for @callback
 *
 * Reads @url into a page_content record (see the top of this file).
 * Fails with %LRS_ERROR_NOT_FOUND when no adapter reads it,
 * %LRS_ERROR_FORBIDDEN when the reader is off here, and the fetch's own
 * error otherwise.
 */
void
lrs_reader_read_async(
	LrsContext           *context,
	const gchar          *url,
	LrsReaderFlags        flags,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsConfig *config;
	g_autoptr(GTask) task = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GError) error = NULL;
	const LrsReaderAdapter *adapter;
	JobState *s;
	JsonNode *cached;
	gint64 timeout_ms;

	g_return_if_fail(LRS_IS_CONTEXT(context));
	config = lrs_context_get_config(context);
	task = g_task_new(context, cancellable, callback, user_data);
	g_task_set_source_tag(task, lrs_reader_read_async);

	/* may the reader run here, and on this URL? */
	if (!lrs_config_get_bool(config, "reader.enabled")) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN, "the reader is disabled (reader.enabled)");
		return;
	}
	if (lrs_config_get_bool(config, "server.public") && !lrs_config_get_bool(config, "reader.allow_public")) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		                        "the reader is off on public instances (reader.allow_public)");
		return;
	}
	if (url == NULL || !lrs_safe_fetch_check_url(url, &error)) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT, "reader: %s",
		                        error != NULL ? error->message : "no URL");
		return;
	}
	uri = parse_uri(url);
	adapter = find_adapter(config, uri, (flags & LRS_READER_FLAG_ANY_PAGE) != 0);
	if (adapter == NULL) {
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_NOT_FOUND, "reader: no adapter reads %s", url);
		return;
	}

	/* a recent record */
	if ((flags & LRS_READER_FLAG_NO_CACHE) == 0 && (cached = from_cache(context, config, adapter, url)) != NULL) {
		g_task_return_pointer(task, cached, (GDestroyNotify)json_node_unref);
		return;
	}

	/* the job, with its own cancellable and deadline */
	s = g_new0(JobState, 1);
	s->job.task = g_object_ref(task);
	s->job.context = context;
	s->job.config = config;
	s->job.adapter = adapter;
	s->job.url = g_strdup(url);
	s->job.uri = g_steal_pointer(&uri);
	s->job.flags = flags;
	s->cancellable = g_cancellable_new();
	if (cancellable != NULL) {
		s->outer = g_object_ref(cancellable);
		s->outer_handler = g_cancellable_connect(cancellable, G_CALLBACK(on_outer_cancelled),
		                                         s->cancellable, NULL);
	}
	g_task_set_task_data(task, s, job_state_free);
	timeout_ms = lrs_config_get_int(config, "reader.timeout_ms");
	if (timeout_ms > 0) {
		s->deadline = g_timeout_source_new((guint)timeout_ms);
		g_source_set_callback(s->deadline, on_deadline, s, NULL);
		g_source_attach(s->deadline, g_main_context_get_thread_default());
	}
	adapter->start(&s->job);
}

/**
 * lrs_reader_read_finish:
 * @context: the context
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the page_content record, a JSON
 *   object whose "schema" is %LRS_READER_SCHEMA
 */
JsonNode *
lrs_reader_read_finish(
	LrsContext    *context,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, context), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
