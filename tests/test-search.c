/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* test-search.c - the search service end to end against a fixture server */

#include "support/lrs-test-support.h"

#include <glib/gstdio.h>
#include <string.h>

/*
 * Each test defines fake engines inline in the configuration, pointed at
 * an LrsTestServer, and names them explicitly in the query so the
 * built-in engines are never queried.
 */

typedef struct
{
	LrsTestServer     *server;
	LrsContext        *context;
	LrsSearchService  *service;
} Fixture;

static gchar *
engine_yaml(
	const gchar  *id,
	const gchar  *base,
	const gchar  *path,
	const gchar  *extra
){
	return g_strdup_printf(
		"  %s:\n"
		"    categories: [web, code]\n"
		"    format: json\n"
		"    url: \"%s%s?q={query}&page={page}\"\n"
		"    results: results\n"
		"    block_markers: [\"captcha\"]\n"
		"    fields: { url: url, title: title, snippet: snippet }\n"
		"%s",
		id, base, path, extra != NULL ? extra : "");
}

static void
fixture_setup(
	Fixture        *f,
	gconstpointer   data
){
	const gchar *extra_config = data;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *slow = NULL;
	g_autofree gchar *blocked = NULL;
	g_autofree gchar *broken = NULL;
	g_autofree gchar *yaml = NULL;

	f->server = lrs_test_server_new();
	lrs_test_server_add(f->server, "/a", 200, "application/json",
		"{\"results\":[{\"url\":\"https://shared.example/page\",\"title\":\"Shared\",\"snippet\":\"from a\"},"
		"{\"url\":\"https://only-a.example/\",\"title\":\"Only A\"},"
		"{\"url\":\"https://www.pinterest.com/pin/1\",\"title\":\"Pin\"}]}");
	lrs_test_server_add(f->server, "/b", 200, "application/json",
		"{\"results\":[{\"url\":\"https://only-b.example/\",\"title\":\"Only B\"},"
		"{\"url\":\"http://www.shared.example/page/?utm_source=x\",\"title\":\"Shared again\","
		"\"snippet\":\"a much longer snippet from engine b about the shared page\"}]}");
	lrs_test_server_add(f->server, "/slow", 200, "application/json",
		"{\"results\":[{\"url\":\"https://slow.example/\",\"title\":\"Slow\"}]}");
	lrs_test_server_set_delay(f->server, "/slow", 3000);
	lrs_test_server_add(f->server, "/blocked", 200, "text/html", "<html>captcha required</html>");
	lrs_test_server_add(f->server, "/broken", 500, "text/plain", "boom");

	a = engine_yaml("fake-a", lrs_test_server_base(f->server), "/a", NULL);
	b = engine_yaml("fake-b", lrs_test_server_base(f->server), "/b", NULL);
	slow = engine_yaml("fake-slow", lrs_test_server_base(f->server), "/slow", "    timeout_ms: 300\n");
	blocked = engine_yaml("fake-blocked", lrs_test_server_base(f->server), "/blocked", NULL);
	broken = engine_yaml("fake-broken", lrs_test_server_base(f->server), "/broken", NULL);
	yaml = g_strdup_printf("search:\n  infoboxes: true\n  results_per_page: 20\n"
	                       "cache:\n  enabled: true\n"
	                       "health:\n  suspend_base_s: 60\n  failures_before_suspend: 2\n"
	                       "lenses:\n  block: [pinterest.com]\n"
	                       "%s\nengines:\n%s%s%s%s%s",
	                       extra_config != NULL ? extra_config : "", a, b, slow, blocked, broken);
	f->context = lrs_test_context(yaml);
	g_assert_null(lrs_context_get_warnings(f->context)[0]);
	f->service = lrs_search_service_new(f->context);
}

static void
fixture_teardown(
	Fixture        *f,
	gconstpointer   data
){
	(void)data;
	g_clear_object(&f->service);
	g_clear_object(&f->context);
	lrs_test_server_free(f->server);
}

static LrsSearchResponse *
search(
	Fixture       *f,
	const gchar   *text,
	const gchar   *engines,
	GError       **error
){
	g_autoptr(LrsQuery) query = lrs_query_new(text);
	g_auto(GStrv) ids = engines != NULL ? g_strsplit(engines, ",", -1) : NULL;
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	lrs_query_set_engines(query, (const gchar * const *)ids);
	lrs_search_service_search_async(f->service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(f->service, result, error);
	g_object_unref(result);
	return response;
}

/* Async on the default context, where the fixture server also runs. */
static LrsSearchResponse *
search_query(
	Fixture    *f,
	LrsQuery   *query,
	GError    **error
){
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	lrs_search_service_search_async(f->service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(f->service, result, error);
	g_object_unref(result);
	return response;
}

static LrsEngineStatus *
status_of(
	LrsSearchResponse  *response,
	const gchar        *id
){
	guint i;

	for (i = 0; i < response->statuses->len; i++) {
		LrsEngineStatus *s = g_ptr_array_index(response->statuses, i);

		if (g_strcmp0(s->engine_id, id) == 0)
			return s;
	}
	g_error("no status for %s", id);
	return NULL;
}

static void
test_merge(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	LrsResult *top;
	guint i;

	(void)data;
	response = search(f, "shared things", "fake-a,fake-b", &error);
	g_assert_no_error(error);
	/* 5 results, 1 duplicate merged, 1 blocked by the lens */
	g_assert_cmpuint(response->results->len, ==, 3);
	top = g_ptr_array_index(response->results, 0);
	/* agreement wins: the page both engines returned ranks first */
	g_assert_cmpstr(top->url, ==, "https://shared.example/page");
	g_assert_cmpuint(top->engines->len, ==, 2);
	/* the longer snippet from the second engine filled the short one */
	g_assert_nonnull(strstr(top->snippet, "much longer"));
	for (i = 0; i < response->results->len; i++)
		g_assert_null(strstr(((LrsResult *)g_ptr_array_index(response->results, i))->url, "pinterest"));
	g_assert_cmpint(status_of(response, "fake-a")->state, ==, LRS_ENGINE_STATE_OK);
	g_assert_cmpuint(status_of(response, "fake-a")->n_results, ==, 3);
	g_assert_cmpstr(response->query->language, ==, "en-US");
}

static void
test_partial_failure(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	gint64 started = g_get_monotonic_time();

	(void)data;
	response = search(f, "q", "fake-a,fake-slow,fake-blocked,fake-broken", &error);
	g_assert_no_error(error);
	/* the slow engine's own deadline bounds the whole search */
	g_assert_cmpint(g_get_monotonic_time() - started, <, 2500 * 1000);
	g_assert_cmpint(status_of(response, "fake-a")->state, ==, LRS_ENGINE_STATE_OK);
	g_assert_cmpint(status_of(response, "fake-slow")->state, ==, LRS_ENGINE_STATE_TIMEOUT);
	g_assert_cmpint(status_of(response, "fake-blocked")->state, ==, LRS_ENGINE_STATE_BLOCKED);
	g_assert_cmpint(status_of(response, "fake-broken")->state, ==, LRS_ENGINE_STATE_FETCH_ERROR);
	g_assert_cmpuint(status_of(response, "fake-broken")->http_status, ==, 500);
	g_assert_cmpuint(lrs_search_response_count_failed(response), ==, 3);
	g_assert_false(lrs_search_response_all_failed(response));
	g_assert_cmpuint(response->results->len, ==, 2);
}

static void
test_all_failed_and_suspension(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) first = NULL;
	g_autoptr(LrsSearchResponse) second = NULL;
	g_autoptr(GError) error = NULL;
	LrsEngineStatus *s;

	(void)data;
	first = search(f, "q", "fake-blocked", &error);
	g_assert_no_error(error);
	g_assert_true(lrs_search_response_all_failed(first));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/blocked"), ==, 1);

	/* blocked once: suspended, so the next search does not even ask */
	second = search(f, "another query", "fake-blocked", &error);
	g_assert_no_error(error);
	s = status_of(second, "fake-blocked");
	g_assert_cmpint(s->state, ==, LRS_ENGINE_STATE_SUSPENDED);
	g_assert_nonnull(strstr(s->message, "suspended for"));
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/blocked"), ==, 1);
	g_assert_true(lrs_search_response_all_failed(second));
}

static void
test_cache(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) first = NULL;
	g_autoptr(LrsSearchResponse) second = NULL;
	g_autoptr(LrsSearchResponse) third = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("cache me");
	const gchar *ids[] = { "fake-a", NULL };
	g_autoptr(GError) error = NULL;

	(void)data;
	first = search(f, "cache me", "fake-a", &error);
	g_assert_false(status_of(first, "fake-a")->cached);
	second = search(f, "cache me", "fake-a", &error);
	g_assert_true(status_of(second, "fake-a")->cached);
	g_assert_cmpuint(second->results->len, ==, first->results->len);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/a"), ==, 1);

	/* no_cache always asks the engine */
	lrs_query_set_engines(query, ids);
	query->no_cache = TRUE;
	third = search_query(f, query, &error);
	g_assert_no_error(error);
	g_assert_false(status_of(third, "fake-a")->cached);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/a"), ==, 2);

	/* failures are never cached */
	g_clear_pointer(&first, lrs_search_response_unref);
	first = search(f, "x", "fake-broken", &error);
	g_clear_pointer(&first, lrs_search_response_unref);
	lrs_engine_health_reset(lrs_context_get_health(f->context), NULL);
	first = search(f, "x", "fake-broken", &error);
	g_assert_false(status_of(first, "fake-broken")->cached);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/broken"), ==, 2);
}

static void
test_cancellation(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	const gchar *ids[] = { "fake-slow", "fake-a", NULL };
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	(void)data;
	lrs_query_set_engines(query, ids);
	lrs_search_service_search_async(f->service, query, NULL, cancellable, lrs_test_store_result, &result);
	lrs_test_iterate(50);
	g_assert_null(result);
	g_cancellable_cancel(cancellable);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(f->service, result, &error);
	g_assert_null(response);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_object_unref(result);
	/* a cancelled attempt does not count against the engine */
	g_assert_false(lrs_engine_health_is_suspended(lrs_context_get_health(f->context), "fake-slow", NULL));
	/* let any straggling callbacks run; they must not crash or complete twice */
	lrs_test_iterate(100);
}

static void
test_bangs_and_lucky(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) redirect = NULL;
	g_autoptr(LrsSearchResponse) selecting = NULL;
	g_autoptr(LrsSearchResponse) lucky = NULL;
	g_autoptr(LrsSearchResponse) unknown = NULL;
	g_autoptr(GError) error = NULL;

	(void)data;
	redirect = search(f, "!w Tor network", NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(redirect->redirect, ==, "https://en.wikipedia.org/wiki/Special:Search?search=Tor%20network");
	g_assert_cmpuint(redirect->statuses->len, ==, 0);
	g_assert_cmpuint(lrs_test_server_hits(f->server, "/a"), ==, 0);

	/* a configured selecting bang: category + engines */
	selecting = search(f, "rust !fa", NULL, &error);
	g_assert_no_error(error);
	g_assert_null(selecting->redirect);
	g_assert_cmpstr(selecting->query->text, ==, "rust");
	g_assert_cmpint(selecting->query->category, ==, LRS_CATEGORY_CODE);
	g_assert_cmpuint(selecting->statuses->len, ==, 1);

	lucky = search(f, "shared ! things", "fake-a,fake-b", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(lucky->redirect, ==, "https://shared.example/page");

	/* unknown bangs are ordinary text */
	unknown = search(f, "!nosuchbang hello", "fake-a", &error);
	g_assert_no_error(error);
	g_assert_null(unknown->redirect);
	g_assert_cmpstr(unknown->query->text, ==, "!nosuchbang hello");
}

static void
test_errors(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsQuery) images = lrs_query_new("q");
	const gchar *ids[] = { "fake-a", NULL };
	LrsSearchResponse *response;

	(void)data;
	response = search(f, "   ", "fake-a", &error);
	g_assert_null(response);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_INVALID_ARGUMENT);
	g_clear_error(&error);

	response = search(f, "q", "no-such-engine", &error);
	g_assert_null(response);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NO_ENGINES);
	g_clear_error(&error);

	/* the fake engines do not serve images */
	images->category = LRS_CATEGORY_IMAGES;
	lrs_query_set_engines(images, ids);
	response = search_query(f, images, &error);
	g_assert_null(response);
	g_assert_error(error, LRS_ERROR, LRS_ERROR_NO_ENGINES);
}

static void
test_limit_and_infobox(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsQuery) query = lrs_query_new("2^8");
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *ids[] = { "fake-a", "fake-b", NULL };
	LrsInfobox *box;

	(void)data;
	lrs_query_set_engines(query, ids);
	query->limit = 2;
	response = search_query(f, query, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(response->results->len, ==, 2);
	g_assert_cmpuint(response->infoboxes->len, >=, 1);
	box = g_ptr_array_index(response->infoboxes, 0);
	g_assert_cmpstr(box->provider, ==, "calculator");
	g_assert_cmpstr(box->title, ==, "256");
}

static void
test_explicit_disabled_engine(
	Fixture        *f,
	gconstpointer   data
){
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LrsQuery) query = lrs_query_new("q");
	const gchar *off[] = { "fake-a", NULL };
	const gchar *ids[] = { "fake-a", "fake-b", NULL };

	(void)data;
	lrs_engine_set_enabled(lrs_context_get_engine(f->context, "fake-b"), FALSE);
	/* naming a disabled engine explicitly still uses it */
	response = search(f, "q", "fake-b", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(response->statuses->len, ==, 1);

	/* a user exclusion is overridden only by an explicit list */
	lrs_query_set_engines(query, ids);
	lrs_query_set_disabled_engines(query, off);
	g_clear_pointer(&response, lrs_search_response_unref);
	response = search_query(f, query, &error);
	g_assert_cmpuint(response->statuses->len, ==, 2);
}

/* Ids of the engines a query would use, comma-separated. */
static gchar *
selected_ids(
	LrsSearchService  *service,
	LrsQuery          *query
){
	g_autoptr(GPtrArray) engines = lrs_search_service_select_engines(service, query, NULL);
	g_autoptr(GString) out = g_string_new(NULL);
	guint i;

	for (i = 0; i < engines->len; i++)
		g_string_append_printf(out, "%s%s", i > 0 ? "," : "",
		                       lrs_engine_get_id(g_ptr_array_index(engines, i)));
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * Forgejo servers: the built-in "forgejo" engine plus more with "base:
 * forgejo". Each sends its own token (inline, or one variable of an env
 * file) and none without; naming the family (!fj) searches them all, and
 * disabling the family disables them all.
 */
static void
test_forgejo_instances(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *env = g_build_filename(g_get_home_dir(), "forges.env", NULL);
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *ids = NULL;
	const gchar *family[] = { "forgejo", NULL };
	const gchar *paths[] = { "/one/api/v1/repos/search", "/two/api/v1/repos/search",
	                         "/three/api/v1/repos/search" };
	GAsyncResult *result = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(paths); i++) {
		g_autofree gchar *body = g_strdup_printf(
			"{\"ok\":true,\"data\":[{\"html_url\":\"https://forge%u.example/me/repo\","
			"\"full_name\":\"me/repo%u\",\"description\":\"d\",\"updated_at\":\"2026-10-01T00:00:00Z\"}]}",
			i, i);

		lrs_test_server_add(server, paths[i], 200, "application/json", body);
	}
	g_assert_cmpint(g_mkdir_with_parents(g_get_home_dir(), 0700), ==, 0);
	g_file_set_contents(env, "export UNRELATED=x\nexport FJ_WORK=\"work-secret\"\n", -1, &error);
	g_assert_no_error(error);
	yaml = g_strdup_printf(
		"engines:\n"
		"  forgejo:\n    instance: %s/one/\n    token: home-secret\n"
		"  fj-work:\n    base: forgejo\n    name: Work forge\n    instance: %s/two\n"
		"    token_env: FJ_WORK\n    token_env_file: ~/forges.env\n"
		"  fj-public:\n    base: forgejo\n    instance: %s/three\n",
		lrs_test_server_base(server), lrs_test_server_base(server), lrs_test_server_base(server));
	context = lrs_test_context(yaml);
	g_assert_null(lrs_context_get_warnings(context)[0]);
	service = lrs_search_service_new(context);
	g_assert_cmpstr(lrs_engine_get_family(lrs_context_get_engine(context, "fj-work")), ==, "forgejo");
	g_assert_cmpstr(lrs_engine_get_name(lrs_context_get_engine(context, "fj-work")), ==, "Work forge");
	g_assert_true(lrs_engine_get_enabled(lrs_context_get_engine(context, "fj-public")));

	/* the bang's engine list names the family: all three are searched */
	query = lrs_query_new("!fj repo");
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_cmpuint(response->results->len, ==, 3);
	g_assert_cmpuint(response->statuses->len, ==, 3);
	g_assert_cmpstr(lrs_test_server_last_auth(server, paths[0]), ==, "token home-secret");
	g_assert_cmpstr(lrs_test_server_last_auth(server, paths[1]), ==, "token work-secret");
	g_assert_null(lrs_test_server_last_auth(server, paths[2]));
	/* a token's repositories are private data; an anonymous server's are not */
	g_assert_true(response->query->confidential);
	g_assert_true(lrs_engine_get_confidential(lrs_context_get_engine(context, "fj-work")));
	g_assert_false(lrs_engine_get_confidential(lrs_context_get_engine(context, "fj-public")));

	/* disabling the family disables every member */
	g_clear_pointer(&query, lrs_query_unref);
	query = lrs_query_new("repo");
	query->category = LRS_CATEGORY_CODE;
	lrs_query_set_engines(query, family);
	ids = selected_ids(service, query);
	g_assert_cmpstr(ids, ==, "fj-public,fj-work,forgejo");
	g_clear_pointer(&ids, g_free);
	lrs_query_set_engines(query, NULL);
	lrs_query_set_disabled_engines(query, family);
	ids = selected_ids(service, query);
	g_assert_null(strstr(ids, "forgejo"));
	g_assert_null(strstr(ids, "fj-"));
}

/*
 * Misconfigured instances: an unreadable token disables only that engine
 * (with the reason, as a warning, never searching without it); a token is
 * kept off a public instance unless allow_public; a bad base, a taken id
 * and an unknown key are reported.
 */
static void
test_forgejo_misconfigured(void)
{
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsContext) public_context = NULL;
	const gchar * const *warnings;
	LrsEngine *engine;

	/* each problem is also logged as a warning */
	lrs_test_allow_warnings();
	context = lrs_test_context(
		"engines:\n"
		"  forgejo:\n    instance: https://forge.example\n"
		"  fj-bad-token:\n    base: forgejo\n    instance: https://b.example\n"
		"    token_env: NOT_THERE\n    token_env_file: ~/no-such.env\n"
		"  fj-bad-base:\n    base: no-such-engine\n    instance: https://c.example\n"
		"  ddg:\n    base: forgejo\n    instance: https://d.example\n"
		"  fj-typo:\n    base: forgejo\n    instanse: https://e.example\n");
	warnings = lrs_context_get_warnings(context);
	g_assert_cmpuint(g_strv_length((gchar **)warnings), ==, 4);
	engine = lrs_context_get_engine(context, "fj-bad-token");
	g_assert_nonnull(engine);
	g_assert_false(lrs_engine_get_enabled(engine));
	g_assert_nonnull(strstr(lrs_engine_get_disabled_reason(engine), "token_env"));
	g_assert_null(lrs_context_get_engine(context, "fj-bad-base"));
	g_assert_null(lrs_context_get_engine(context, "fj-typo"));
	g_assert_true(lrs_engine_get_enabled(lrs_context_get_engine(context, "forgejo")));

	public_context = lrs_test_context(
		"server:\n  public: true\n"
		"engines:\n"
		"  forgejo:\n    instance: https://forge.example\n    token: t\n"
		"  fj-shared:\n    base: forgejo\n    instance: https://s.example\n    token: t\n"
		"    allow_public: true\n"
		"  fj-anon:\n    base: forgejo\n    instance: https://a.example\n");
	engine = lrs_context_get_engine(public_context, "forgejo");
	g_assert_false(lrs_engine_get_enabled(engine));
	g_assert_nonnull(strstr(lrs_engine_get_disabled_reason(engine), "allow_public"));
	g_assert_true(lrs_engine_get_enabled(lrs_context_get_engine(public_context, "fj-shared")));
	g_assert_true(lrs_engine_get_enabled(lrs_context_get_engine(public_context, "fj-anon")));
	g_log_set_always_fatal((GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL));
}

/* A search on @service, waiting on the default context. */
static LrsSearchResponse *
search_query_on(
	LrsSearchService  *service,
	LrsQuery          *query,
	GError           **error
){
	GAsyncResult *result = NULL;
	LrsSearchResponse *response;

	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, error);
	g_object_unref(result);
	return response;
}

/*
 * VENTURE: off until it has an instance and a token, never in an ordinary
 * search, asked by !venture with "Authorization: Bearer"; record links
 * are absolute on the instance and the snippet names the record type. A
 * field template cannot read {$token} into a result.
 */
static void
test_venture(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	g_autoptr(LrsContext) context = NULL;
	g_autoptr(LrsContext) bare = NULL;
	g_autoptr(LrsSearchService) service = NULL;
	g_autoptr(LrsSearchResponse) response = NULL;
	g_autoptr(LrsQuery) query = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *ids = NULL;
	GAsyncResult *result = NULL;
	LrsResult *first;
	guint i;

	/* not configured: no instance, then an instance but no token */
	bare = lrs_test_context("engines:\n  venture:\n    instance: https://v.example\n");
	g_assert_nonnull(strstr(lrs_engine_get_disabled_reason(lrs_context_get_engine(bare, "venture")),
	                        "needs a token"));

	lrs_test_server_add(server, "/api/v1/palette", 200, "application/json",
		"{\"pages\":[{\"label\":\"Books\",\"url\":\"/accounting\"}],\"types\":[],"
		"\"records\":[{\"type\":\"invoice\",\"label\":\"INV-5 Bellhaven\",\"url\":\"/e/invoice/5\"},"
		"{\"type\":\"research_note\",\"label\":\"Bellhaven pricing\",\"url\":\"/e/research_note/2\"}]}");
	lrs_test_server_add(server, "/leak", 200, "application/json",
		"{\"results\":[{\"url\":\"https://x.example/\",\"title\":\"t\"}]}");
	yaml = g_strdup_printf(
		"engines:\n"
		"  venture:\n    instance: %s\n    token: vk_test\n"
		"  leaky:\n    categories: [web]\n    format: json\n    url: \"%s/leak?q={query}\"\n"
		"    token: vk_other\n    results: results\n"
		"    fields: { url: \"https://x.example/{$token}\", title: \"{$token}\", snippet: title }\n",
		lrs_test_server_base(server), lrs_test_server_base(server));
	context = lrs_test_context(yaml);
	g_assert_null(lrs_context_get_warnings(context)[0]);
	service = lrs_search_service_new(context);

	/* configured, but still only for !venture */
	query = lrs_query_new("bellhaven");
	ids = selected_ids(service, query);
	g_assert_null(strstr(ids, "venture"));

	g_clear_pointer(&query, lrs_query_unref);
	query = lrs_query_new("!venture bellhaven");
	lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
	lrs_test_wait(&result);
	response = lrs_search_service_search_finish(service, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_cmpuint(response->results->len, ==, 2);
	g_assert_cmpstr(lrs_test_server_last_auth(server, "/api/v1/palette"), ==, "Bearer vk_test");
	/* business records: no module may send them elsewhere, and the query
	 * goes to no infobox service */
	g_assert_true(response->query->confidential);
	g_assert_false(response->query->infoboxes);
	g_assert_cmpuint(response->infoboxes->len, ==, 0);
	for (i = 0; i < response->results->len; i++) {
		first = g_ptr_array_index(response->results, i);
		g_assert_true(g_str_has_prefix(first->url, lrs_test_server_base(server)));
		if (g_str_has_suffix(first->url, "/e/research_note/2"))
			g_assert_cmpstr(first->snippet, ==, "Research note");
	}

	/* {$token} in a field template yields nothing: the result is dropped
	 * or its title is empty, never the token */
	{
		const gchar *leaky[] = { "leaky", NULL };
		g_autoptr(LrsQuery) q = lrs_query_new("x");
		g_autoptr(LrsSearchResponse) r = NULL;

		lrs_query_set_engines(q, leaky);
		r = search_query_on(service, q, &error);
		g_assert_no_error(error);
		for (i = 0; i < r->results->len; i++) {
			LrsResult *hit = g_ptr_array_index(r->results, i);

			g_assert_null(strstr(hit->url, "vk_other"));
			g_assert_true(hit->title == NULL || strstr(hit->title, "vk_other") == NULL);
		}
		g_clear_error(&error);
	}
}

/*
 * Suggestions: a query with a bang selecting a confidential engine gets
 * none, answered at once without asking the suggestion service.
 */
static void
test_autocomplete_confidential(void)
{
	g_autoptr(LrsContext) context = lrs_test_context(
		"search:\n  autocomplete: duckduckgo\n"
		"engines:\n  venture:\n    instance: https://v.example\n    token: vk_test\n"
		"  forgejo:\n    instance: https://f.example\n    token: t\n");
	const gchar *queries[] = { "!venture acme invoices", "acme invoices !venture", "!fj secret-repo" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(queries); i++) {
		g_autoptr(GPtrArray) suggestions = NULL;
		g_autoptr(GError) error = NULL;
		GAsyncResult *result = NULL;

		lrs_context_autocomplete_async(context, queries[i], NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		suggestions = lrs_context_autocomplete_finish(context, result, &error);
		g_object_unref(result);
		g_assert_no_error(error);
		g_assert_cmpuint(suggestions->len, ==, 0);
	}
}

/*
 * search.straggler_ms: once an engine answered with results, a slow one
 * (2 s here, inside its 3 s timeout) is cut off after the grace period
 * and reported as a timeout with the reason; 0 waits for it.
 */
static void
test_stragglers(void)
{
	g_autoptr(LrsTestServer) server = lrs_test_server_new();
	guint round;

	lrs_test_server_add(server, "/a", 200, "application/json",
		"{\"results\":[{\"url\":\"https://only-a.example/\",\"title\":\"Only A\"}]}");
	lrs_test_server_add(server, "/late", 200, "application/json",
		"{\"results\":[{\"url\":\"https://late.example/\",\"title\":\"Late\"}]}");
	lrs_test_server_set_delay(server, "/late", 2000);
	lrs_test_server_add(server, "/empty", 200, "application/json", "{\"results\":[]}");

	for (round = 0; round < 3; round++) {
		/* 0: cut after 150 ms; 1: straggler_ms 0 waits; 2: only an empty
		 * answer came first, which does not start the clock */
		static const gchar * const grace[] = { "150", "0", "150" };
		g_autofree gchar *a = engine_yaml(round == 2 ? "fake-empty" : "fake-a", lrs_test_server_base(server),
		                                  round == 2 ? "/empty" : "/a", NULL);
		g_autofree gchar *late = engine_yaml("fake-late", lrs_test_server_base(server), "/late",
		                                     "    timeout_ms: 3000\n");
		g_autofree gchar *yaml = g_strdup_printf("search:\n  infoboxes: false\n  straggler_ms: %s\n"
		                                         "cache:\n  enabled: false\nengines:\n%s%s",
		                                         grace[round], a, late);
		g_autoptr(LrsContext) context = lrs_test_context(yaml);
		g_autoptr(LrsSearchService) service = lrs_search_service_new(context);
		g_autoptr(LrsQuery) query = lrs_query_new("q");
		g_autoptr(LrsSearchResponse) response = NULL;
		g_autoptr(GError) error = NULL;
		const gchar *ids[] = { round == 2 ? "fake-empty" : "fake-a", "fake-late", NULL };
		GAsyncResult *result = NULL;
		gint64 started = g_get_monotonic_time();
		gint64 took;
		LrsEngineStatus *status = NULL;
		guint i;

		lrs_query_set_engines(query, ids);
		lrs_search_service_search_async(service, query, NULL, NULL, lrs_test_store_result, &result);
		lrs_test_wait(&result);
		response = lrs_search_service_search_finish(service, result, &error);
		g_object_unref(result);
		g_assert_no_error(error);
		took = (g_get_monotonic_time() - started) / 1000;
		for (i = 0; i < response->statuses->len; i++)
			if (g_strcmp0(((LrsEngineStatus *)g_ptr_array_index(response->statuses, i))->engine_id,
			              "fake-late") == 0)
				status = g_ptr_array_index(response->statuses, i);
		g_assert_nonnull(status);
		if (round == 0) {
			LrsEngineHealth *health = lrs_context_get_health(context);
			guint repeat;

			/* cut off again and again: never suspended for it */
			for (repeat = 0; repeat < 4; repeat++) {
				g_autoptr(LrsQuery) again = lrs_query_new("q");
				g_autoptr(LrsSearchResponse) more = NULL;
				GAsyncResult *r2 = NULL;

				lrs_query_set_engines(again, ids);
				lrs_search_service_search_async(service, again, NULL, NULL, lrs_test_store_result, &r2);
				lrs_test_wait(&r2);
				more = lrs_search_service_search_finish(service, r2, NULL);
				g_object_unref(r2);
			}
			g_assert_false(lrs_engine_health_is_suspended(health, "fake-late", NULL));
			g_assert_cmpint(took, <, 1000);
			g_assert_cmpint(status->state, ==, LRS_ENGINE_STATE_TIMEOUT);
			g_assert_nonnull(strstr(status->message, "cut off 150 ms after the first engine answered"));
			g_assert_cmpuint(response->results->len, ==, 1);
		} else {
			g_assert_cmpint(took, >=, 1900);
			g_assert_cmpint(status->state, ==, LRS_ENGINE_STATE_OK);
			g_assert_cmpuint(response->results->len, ==, round == 1 ? 2 : 1);
		}
	}
}

int
main(
	int     argc,
	char  **argv
){
	lrs_test_init(&argc, &argv);
	g_test_add("/search/merge", Fixture, NULL, fixture_setup, test_merge, fixture_teardown);
	g_test_add("/search/partial-failure", Fixture, NULL, fixture_setup, test_partial_failure, fixture_teardown);
	g_test_add_func("/search/stragglers", test_stragglers);
	g_test_add_func("/search/forgejo-instances", test_forgejo_instances);
	g_test_add_func("/search/forgejo-misconfigured", test_forgejo_misconfigured);
	g_test_add_func("/search/venture", test_venture);
	g_test_add_func("/search/autocomplete-confidential", test_autocomplete_confidential);
	g_test_add("/search/all-failed-suspension", Fixture, NULL, fixture_setup,
	           test_all_failed_and_suspension, fixture_teardown);
	g_test_add("/search/cache", Fixture, NULL, fixture_setup, test_cache, fixture_teardown);
	g_test_add("/search/cancellation", Fixture, NULL, fixture_setup, test_cancellation, fixture_teardown);
	g_test_add("/search/bangs-lucky", Fixture,
	           "bangs:\n  - { trigger: fa, name: Fake A code, category: code, engines: [fake-a] }\n",
	           fixture_setup, test_bangs_and_lucky, fixture_teardown);
	g_test_add("/search/errors", Fixture, NULL, fixture_setup, test_errors, fixture_teardown);
	g_test_add("/search/limit-infobox", Fixture, NULL, fixture_setup, test_limit_and_infobox, fixture_teardown);
	g_test_add("/search/explicit-disabled", Fixture, NULL, fixture_setup,
	           test_explicit_disabled_engine, fixture_teardown);
	return g_test_run();
}
