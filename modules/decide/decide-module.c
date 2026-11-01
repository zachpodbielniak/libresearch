/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-module.c - typed AI decisions on search results (ai-glib AiDecider) */

#include <libresearch.h>
#include <ai-glib.h>
#include <string.h>

#include "decide-backend.h"
#include "decide-module.h"
#include "decide-relevance.h"

/*
 * The "decide" module (built with `make AI=1`, opt-in: modules.decide.
 * enabled) asks a decision model (TypeSafe Jev, a local Ollama decision
 * model such as tev1, or Laya; anything ai-glib's AiDecider supports)
 * typed questions about search results and acts on the probabilities.
 *
 * Relevance filter (an asynchronous LrsResultFilter): one request per
 * search asks, for each of the top max_results results, "is this about
 * what the query is looking for?". Results below drop_below are hidden
 * (still listed as "N hidden by Jev" with their score, never silent),
 * the rest are demoted by how unsure the model is, and the probability
 * can be shown (annotate). Answers are cached per backend, query and URL,
 * so a repeated search costs nothing. A failed or slow decision never
 * fails the search: the results go out unfiltered and the log says why.
 */

/* ------------------------------------------------------------------------ */
/* Settings (modules.decide)                                                */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gchar               *backend;
	gchar               *model;
	gchar               *base_url;
	gchar               *api_key_file;
	gchar               *ai_config;
	gchar               *display_name;
	gint64               timeout_ms;
	gboolean             relevance;
	LrsRelevancePolicy   policy;
	guint                categories;     /* bit per LrsCategory */
	gint64               max_results;
	gint64               cache_ttl;
	gboolean             allow_public;
} Settings;

static void
settings_clear(
	Settings  *s
){
	g_free(s->backend);
	g_free(s->model);
	g_free(s->base_url);
	g_free(s->api_key_file);
	g_free(s->ai_config);
	g_free(s->display_name);
	memset(s, 0, sizeof *s);
}

static void
settings_defaults(
	Settings  *s
){
	settings_clear(s);
	s->backend = g_strdup("auto");
	s->model = g_strdup("");
	s->base_url = g_strdup("");
	s->api_key_file = g_strdup("");
	s->ai_config = g_strdup("");
	s->display_name = g_strdup("");
	s->timeout_ms = 5000;
	s->relevance = TRUE;
	s->policy.drop_below = 0.15;
	s->policy.demote = TRUE;
	s->policy.annotate = FALSE;
	s->categories = (1u << LRS_CATEGORY_WEB) | (1u << LRS_CATEGORY_NEWS) | (1u << LRS_CATEGORY_CODE);
	s->max_results = 30;
	s->cache_ttl = 86400;
}

struct _LrsDecideModule
{
	LrsModule    parent_instance;
	Settings     settings;
	LrsContext  *context;     /* borrowed while active */
	AiConfig    *ai_config;
	GObject     *decider;     /* AiDecider */
	gchar       *label;       /* "typesafe / jev-latest" */
	gchar       *name;        /* "Jev": what hidden results say */
};

static void result_filter_init(LrsResultFilterInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsDecideModule, lrs_decide_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_RESULT_FILTER, result_filter_init))

/* ------------------------------------------------------------------------ */
/* Decision cache                                                           */
/* ------------------------------------------------------------------------ */

/* The cache key: backend and model, the query (case-folded) and the URL. */
static gchar *
cache_key(
	LrsDecideModule  *self,
	const gchar      *query,
	const gchar      *url
){
	g_autofree gchar *folded = g_utf8_casefold(query, -1);
	g_autofree gchar *text = g_strdup_printf("relevance\n%s\n%s\n%s", self->label, folded, url);

	return g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
}

/* A cached probability, or -1. */
static gdouble
cache_get(
	LrsDecideModule  *self,
	const gchar      *key
){
	LrsCache *cache = self->context != NULL ? lrs_context_get_cache(self->context) : NULL;
	g_autoptr(GBytes) data = NULL;
	g_autofree gchar *text = NULL;
	gchar *end = NULL;
	gdouble p;

	if (cache == NULL || self->settings.cache_ttl == 0)
		return -1.0;
	data = lrs_cache_lookup(cache, "decide", key, self->settings.cache_ttl, NULL);
	if (data == NULL)
		return -1.0;
	text = g_strndup(g_bytes_get_data(data, NULL), g_bytes_get_size(data));
	p = g_ascii_strtod(text, &end);
	return end != text && p >= 0.0 && p <= 1.0 ? p : -1.0;
}

static void
cache_put(
	LrsDecideModule  *self,
	const gchar      *key,
	gdouble           probability
){
	LrsCache *cache = self->context != NULL ? lrs_context_get_cache(self->context) : NULL;
	gchar text[G_ASCII_DTOSTR_BUF_SIZE];
	g_autoptr(GBytes) data = NULL;

	if (cache == NULL || self->settings.cache_ttl == 0)
		return;
	g_ascii_dtostr(text, sizeof text, probability);
	data = g_bytes_new(text, strlen(text));
	lrs_cache_store(cache, "decide", key, data, "text/plain", NULL);
}

/* ------------------------------------------------------------------------ */
/* LrsResultFilter (async)                                                  */
/* ------------------------------------------------------------------------ */

typedef struct
{
	LrsDecideModule  *self;
	GPtrArray        *all;      /* the search's results (ref) */
	GPtrArray        *judged;   /* LrsResult refs asked about, r1..rN */
	gchar            *query;
	gint64            started;
} Job;

static void
job_free(
	gpointer  data
){
	Job *job = data;

	g_object_unref(job->self);
	g_ptr_array_unref(job->all);
	g_ptr_array_unref(job->judged);
	g_free(job->query);
	g_free(job);
}

static void
on_decided(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	Job *job = g_task_get_task_data(task);
	g_autoptr(AiDecisionResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	guint dropped = 0;  /* hidden, still disclosed */
	guint i;

	response = ai_decider_decide_finish(AI_DECIDER(source), result, &error);
	if (response == NULL) {
		/* fail open: the search goes on unfiltered; the service logs it */
		g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_NETWORK,
		                        "relevance decision failed (%s): %s", job->self->label, error->message);
		return;
	}
	for (i = 0; i < job->judged->len; i++) {
		LrsResult *r = g_ptr_array_index(job->judged, i);
		g_autofree gchar *id = g_strdup_printf("r%u", i + 1);
		gdouble p = ai_decision_response_get_probability(response, id, NULL);
		g_autofree gchar *key = NULL;

		if (p < 0.0)
			continue;
		key = cache_key(job->self, job->query, r->url);
		cache_put(job->self, key, p);
		dropped += lrs_decide_relevance_apply(job->all, r, p, &job->self->settings.policy);
	}
	g_debug("decide: %u results judged by %s in %" G_GINT64_FORMAT " ms, %u hidden",
	        job->judged->len, job->self->label, (g_get_monotonic_time() - job->started) / 1000, dropped);
	g_task_return_boolean(task, TRUE);
}

static void
filter_async(
	LrsResultFilter      *filter,
	LrsQuery             *query,
	GPtrArray            *results,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	LrsDecideModule *self = LRS_DECIDE_MODULE(filter);
	Settings *s = &self->settings;
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
	g_autoptr(GPtrArray) ranked = NULL;
	g_autoptr(AiDecisionRequest) request = NULL;
	g_autoptr(GError) error = NULL;
	Job *job;
	guint i;

	/* confidential results (a token's repositories, business records)
	 * are never sent to the decision model */
	if (!s->relevance || self->decider == NULL || results->len == 0 || query->confidential ||
	    (s->categories & (1u << query->category)) == 0) {
		g_task_return_boolean(task, TRUE);
		return;
	}

	job = g_new0(Job, 1);
	job->self = g_object_ref(self);
	job->all = g_ptr_array_ref(results);
	job->judged = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	job->query = g_strdup(query->text);
	job->started = g_get_monotonic_time();
	g_task_set_task_data(task, job, job_free);

	/* the top max_results by current score; cached answers apply at once */
	ranked = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	for (i = 0; i < results->len; i++)
		g_ptr_array_add(ranked, lrs_result_ref(g_ptr_array_index(results, i)));
	lrs_ranker_sort(ranked);
	for (i = 0; i < ranked->len && (gint64)i < s->max_results; i++) {
		LrsResult *r = g_ptr_array_index(ranked, i);
		g_autofree gchar *key = cache_key(self, query->text, r->url);
		gdouble p = cache_get(self, key);

		if (p >= 0.0)
			lrs_decide_relevance_apply(results, r, p, &s->policy);
		else
			g_ptr_array_add(job->judged, lrs_result_ref(r));
	}
	if (job->judged->len == 0) {
		g_task_return_boolean(task, TRUE);
		return;
	}

	request = lrs_decide_relevance_request(query->text, lrs_category_to_string(query->category),
	                                       job->judged, &error);
	if (request == NULL) {
		g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	ai_decider_decide_async(AI_DECIDER(self->decider), request, cancellable, on_decided,
	                        g_steal_pointer(&task));
}

static gboolean
filter_finish(
	LrsResultFilter  *filter,
	GAsyncResult     *result,
	GError          **error
){
	(void)filter;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
result_filter_init(LrsResultFilterInterface *iface)
{
	iface->filter_async = filter_async;
	iface->filter_finish = filter_finish;
}

/* ------------------------------------------------------------------------ */
/* LrsModule                                                                */
/* ------------------------------------------------------------------------ */

static gboolean
read_bool(
	YamlMapping  *config,
	const gchar  *key,
	gboolean     *out,
	GError      **error
){
	const gchar *text = yaml_mapping_get_string_member(config, key);

	if (text == NULL)
		return TRUE;
	if (g_ascii_strcasecmp(text, "true") == 0 || g_ascii_strcasecmp(text, "yes") == 0 ||
	    g_ascii_strcasecmp(text, "on") == 0) {
		*out = TRUE;
		return TRUE;
	}
	if (g_ascii_strcasecmp(text, "false") == 0 || g_ascii_strcasecmp(text, "no") == 0 ||
	    g_ascii_strcasecmp(text, "off") == 0) {
		*out = FALSE;
		return TRUE;
	}
	g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.decide.%s must be true or false", key);
	return FALSE;
}

static gboolean
read_int(
	YamlMapping  *config,
	const gchar  *key,
	gint64        min,
	gint64        max,
	gint64       *out,
	GError      **error
){
	const gchar *text = yaml_mapping_get_string_member(config, key);
	gchar *end = NULL;
	gint64 value;

	if (text == NULL)
		return TRUE;
	value = g_ascii_strtoll(text, &end, 10);
	if (end == text || *end != '\0' || value < min || value > max) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "modules.decide.%s must be an integer from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT,
		            key, min, max);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

static gboolean
read_probability(
	YamlMapping  *config,
	const gchar  *key,
	gdouble      *out,
	GError      **error
){
	const gchar *text = yaml_mapping_get_string_member(config, key);
	gchar *end = NULL;
	gdouble value;

	if (text == NULL)
		return TRUE;
	value = g_ascii_strtod(text, &end);
	if (end == text || *end != '\0' || value < 0.0 || value > 1.0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.decide.%s must be a number from 0 to 1", key);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

static void
read_string(
	YamlMapping  *config,
	const gchar  *key,
	gchar       **out
){
	const gchar *text = yaml_mapping_get_string_member(config, key);

	if (text == NULL)
		return;
	g_free(*out);
	*out = g_strdup(text);
}

/* categories: a list of category names */
static gboolean
read_categories(
	YamlMapping  *config,
	guint        *out,
	GError      **error
){
	YamlSequence *list;
	guint bits = 0;
	guint i;

	if (yaml_mapping_get_member(config, "categories") == NULL)
		return TRUE;
	list = yaml_mapping_get_sequence_member(config, "categories");
	if (list == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "modules.decide.categories must be a list, e.g. [web, news, code]");
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(list); i++) {
		const gchar *name = yaml_sequence_get_string_element(list, i);
		LrsCategory category;

		if (name == NULL || !lrs_category_from_string(name, &category)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "modules.decide.categories: unknown category '%s'", name != NULL ? name : "");
			return FALSE;
		}
		bits |= 1u << category;
	}
	*out = bits;
	return TRUE;
}

static gboolean
lrs_decide_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	LrsDecideModule *self = LRS_DECIDE_MODULE(module);
	static const gchar * const known[] = {
		"enabled", "backend", "model", "base_url", "api_key_file", "ai_config", "timeout_ms",
		"relevance", "drop_below", "demote", "annotate", "categories", "max_results", "cache_ttl",
		"allow_public", "display_name", NULL
	};
	Settings s = { 0 };
	g_autoptr(GList) members = NULL;
	GList *l;

	settings_defaults(&s);
	if (config != NULL) {
		members = yaml_mapping_get_members(config);
		for (l = members; l != NULL; l = l->next) {
			if (!g_strv_contains(known, l->data)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.decide: unknown key '%s'",
				            (const gchar *)l->data);
				settings_clear(&s);
				return FALSE;
			}
		}
		read_string(config, "backend", &s.backend);
		read_string(config, "model", &s.model);
		read_string(config, "base_url", &s.base_url);
		read_string(config, "api_key_file", &s.api_key_file);
		read_string(config, "ai_config", &s.ai_config);
		read_string(config, "display_name", &s.display_name);
		if (!read_int(config, "timeout_ms", 100, 60000, &s.timeout_ms, error) ||
		    !read_bool(config, "relevance", &s.relevance, error) ||
		    !read_probability(config, "drop_below", &s.policy.drop_below, error) ||
		    !read_bool(config, "demote", &s.policy.demote, error) ||
		    !read_bool(config, "annotate", &s.policy.annotate, error) ||
		    !read_categories(config, &s.categories, error) ||
		    !read_int(config, "max_results", 1, 100, &s.max_results, error) ||
		    !read_int(config, "cache_ttl", 0, 2592000, &s.cache_ttl, error) ||
		    !read_bool(config, "allow_public", &s.allow_public, error)) {
			settings_clear(&s);
			return FALSE;
		}
		if (lrs_decide_backend_resolve(s.backend) == NULL) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
			            "modules.decide.backend: unknown backend '%s' (auto, typesafe, jev, ollama, laya)",
			            s.backend);
			settings_clear(&s);
			return FALSE;
		}
	}
	settings_clear(&self->settings);
	self->settings = s;
	self->settings.policy.hidden_by = self->name;
	return TRUE;
}

/* @path with a leading "~/" expanded to the home directory. */
static gchar *
expand_home(
	const gchar  *path
){
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_strdup(path);
}

/* The API key from api_key_file, or NULL to use the environment. */
static gboolean
read_api_key(
	const gchar  *path,
	gchar       **out,
	GError      **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *expanded = NULL;
	g_autoptr(GError) local = NULL;

	*out = NULL;
	if (path[0] == '\0')
		return TRUE;
	expanded = expand_home(path);
	if (!g_file_get_contents(expanded, &text, NULL, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.decide.api_key_file: %s", local->message);
		return FALSE;
	}
	*out = g_strdup(g_strstrip(text));
	return TRUE;
}

/*
 * The short name hidden results are marked with: display_name when set,
 * otherwise the model's first word capitalised ("jev-latest" -> "Jev",
 * "tev1:latest" -> "Tev1"), or the backend's for a default model.
 */
static gchar *
display_name_for(
	const gchar  *configured,
	const gchar  *label
){
	const gchar *slash = strstr(label, " / ");
	g_autofree gchar *word = NULL;
	gsize len;

	if (configured[0] != '\0')
		return g_strdup(configured);
	if (slash != NULL && strcmp(slash + 3, "default") != 0)
		word = g_strdup(slash + 3);
	else
		word = slash != NULL ? g_strndup(label, (gsize)(slash - label)) : g_strdup(label);
	len = strcspn(word, "-:/ ");
	word[len] = '\0';
	if (word[0] == '\0')
		return g_strdup("decide");
	word[0] = g_ascii_toupper(word[0]);
	return g_steal_pointer(&word);
}

static gboolean
lrs_decide_module_activate(
	LrsModule   *module,
	LrsContext  *context,
	GError     **error
){
	LrsDecideModule *self = LRS_DECIDE_MODULE(module);
	Settings *s = &self->settings;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *api_key = NULL;

	/* every search would cost money and send results to a third party */
	if (lrs_config_get_bool(lrs_context_get_config(context), "server.public") && !s->allow_public) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		            "the decide module does not run on a server.public instance unless "
		            "modules.decide.allow_public is true");
		return FALSE;
	}
	g_clear_object(&self->ai_config);
	self->ai_config = ai_config_new();
	if (s->ai_config[0] != '\0') {
		g_autofree gchar *path = expand_home(s->ai_config);

		if (!ai_config_load_from_file(self->ai_config, path, &local)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.decide.ai_config: %s", local->message);
			return FALSE;
		}
	}
	if (!read_api_key(s->api_key_file, &api_key, error))
		return FALSE;

	g_clear_object(&self->decider);
	g_clear_pointer(&self->label, g_free);
	self->decider = lrs_decide_backend_new(s->backend, s->model, s->base_url, api_key,
	                                       (guint)s->timeout_ms, self->ai_config, &self->label, error);
	if (self->decider == NULL)
		return FALSE;
	g_free(self->name);
	self->name = display_name_for(s->display_name, self->label);
	s->policy.hidden_by = self->name;
	self->context = context;
	g_message("decide: using %s%s", self->label, s->relevance ? " to filter results by relevance" : "");
	return TRUE;
}

static void
lrs_decide_module_deactivate(
	LrsModule  *module
){
	LrsDecideModule *self = LRS_DECIDE_MODULE(module);

	g_clear_object(&self->decider);
	self->context = NULL;
}

static void
lrs_decide_module_finalize(GObject *object)
{
	LrsDecideModule *self = LRS_DECIDE_MODULE(object);

	g_clear_object(&self->decider);
	g_clear_object(&self->ai_config);
	g_free(self->label);
	g_free(self->name);
	settings_clear(&self->settings);
	G_OBJECT_CLASS(lrs_decide_module_parent_class)->finalize(object);
}

static void
lrs_decide_module_class_init(LrsDecideModuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_decide_module_finalize;
	LRS_MODULE_CLASS(klass)->configure = lrs_decide_module_configure;
	LRS_MODULE_CLASS(klass)->activate = lrs_decide_module_activate;
	LRS_MODULE_CLASS(klass)->deactivate = lrs_decide_module_deactivate;
}

static void
lrs_decide_module_init(LrsDecideModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "decide",
	                    "Typed AI decisions on results: relevance filtering (ai-glib AiDecider)",
	                    LRS_VERSION_STRING);
	/* installing the module never turns it on: modules.decide.enabled: true */
	lrs_module_set_opt_in(LRS_MODULE(self), TRUE);
	/* after other filters, so it judges the results that will be shown */
	lrs_module_set_priority(LRS_MODULE(self), 900);
	settings_defaults(&self->settings);
}
