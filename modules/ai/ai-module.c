/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-module.c - AI summaries of search results and follow-up chat (ai-glib) */

#include <libresearch.h>
#include <ai-glib.h>
#include <string.h>

#include "ai-policy.h"
#include "ai-render.h"

/*
 * The "ai" module (built with `make AI=1`, opt-in: modules.ai.enabled).
 *
 * On a results page it adds a panel that summarizes the results with the
 * provider and model ai-tui uses (apps.ai-tui in ai-glib's config.yaml,
 * unless modules.ai.provider / model say otherwise), citing them as [n],
 * and then answers follow-up questions about them.
 *
 * Flow (all under /x/ai, htmx-driven, no inline script):
 *   panel   rendering the results page creates a conversation holding a
 *           snapshot of the top results, addressed by a 128-bit random id
 *   start   POST: fetch the top pages' text (through the SSRF guard), then
 *           ask the model for the summary; returns the chat body
 *   poll    GET: the chat body; while the model is still answering it
 *           shows the text so far and polls again
 *   ask     POST: append a follow-up question and ask the model
 *   research POST: deep research, a new conversation over the pages a
 *           relevance filter (decide) rated relevant, or the top pages:
 *           read research_pages pages in full (research_chars each),
 *           then a longer, structured answer citing every statement
 *
 * Conversations live in memory only, expire after ttl seconds unused and
 * are capped in number. Generation starts are rate-limited per client and
 * in total. Local file access and commands are denied (ai-policy.c).
 */

#include "ai-module.h"

/* ------------------------------------------------------------------------ */
/* Settings (modules.ai)                                                    */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gchar     *provider;          /* "" = the app scope's default */
	gchar     *model;             /* "" = the app scope's default */
	gchar     *app;               /* ai-glib default scope, "ai-tui" */
	gchar     *ai_config;         /* extra ai-glib config file, "" none */
	gboolean   allow_files;       /* let agent CLIs read/write files */
	gboolean   allow_public;      /* run on a server.public instance */
	gboolean   auto_summary;      /* summarize without a click */
	gint64     max_results;       /* results given to the model */
	gint64     read_pages;        /* top pages whose text is fetched */
	gint64     page_chars;        /* characters kept per page */
	gint64     max_tokens;        /* answer length cap */
	gint64     timeout;           /* seconds per answer */
	gint64     ttl;               /* seconds a conversation lives unused */
	gint64     max_conversations;
	gint64     max_turns;         /* questions per conversation */
	gint64     per_minute;        /* starts + questions per client */
	gint64     max_busy;          /* answers generated at once */
	gchar     *system_prompt;     /* "" = built in */
	gchar     *workdir;           /* agent CLI working directory */
	gboolean   research;          /* offer deep research */
	gint64     research_pages;    /* pages read in full */
	gint64     research_chars;    /* characters kept per page */
	gdouble    research_min_relevance;
	gint64     research_max_tokens;
} Settings;

static void
settings_clear(
	Settings  *s
){
	g_free(s->provider);
	g_free(s->model);
	g_free(s->app);
	g_free(s->ai_config);
	g_free(s->system_prompt);
	g_free(s->workdir);
	memset(s, 0, sizeof *s);
}

static void
settings_defaults(
	Settings  *s
){
	settings_clear(s);
	s->provider = g_strdup("");
	s->model = g_strdup("");
	s->app = g_strdup("ai-tui");
	s->ai_config = g_strdup("");
	s->system_prompt = g_strdup("");
	s->workdir = g_strdup("");
	s->max_results = 8;
	s->read_pages = 3;
	s->page_chars = 4000;
	s->max_tokens = 1024;
	s->timeout = 180;
	s->ttl = 3600;
	s->max_conversations = 200;
	s->max_turns = 20;
	s->per_minute = 6;
	s->max_busy = 4;
	s->research = TRUE;
	s->research_pages = 6;
	s->research_chars = 12000;
	s->research_min_relevance = 0.7;
	s->research_max_tokens = 3000;
}

/* ------------------------------------------------------------------------ */
/* Conversations                                                            */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gboolean   user;      /* a question; FALSE: an answer */
	gboolean   hidden;    /* the grounding prompt is not shown */
	GString   *text;
	gboolean   done;
	gchar     *error;
} Turn;

typedef struct
{
	gint            ref_count;
	LrsAiModule    *module;     /* borrowed: the module outlives its chats */
	gchar          *id;
	gchar          *query;
	GPtrArray      *pool;       /* LrsResult: every result of the page (refs) */
	GPtrArray      *sources;    /* LrsResult (owned refs), numbered [n] */
	GPtrArray      *excerpts;   /* gchar* page text per source, or NULL */
	GPtrArray      *turns;      /* Turn* */
	GList          *messages;   /* AiMessage history (owned) */
	GObject        *provider;
	GCancellable   *cancellable;
	guint           timeout_id;
	gulong          delta_id;
	guint           pending_fetches;
	gboolean        started;
	gboolean        busy;
	gboolean        research;   /* a deep research conversation */
	gboolean        judged;     /* research sources chosen by relevance */
	gint64          page_chars; /* characters kept per page read */
	gint64          max_tokens; /* answer length cap */
	gint64          used;
} Chat;

struct _LrsAiModule
{
	LrsModule        parent_instance;
	Settings         settings;
	LrsContext      *context;      /* borrowed while active */
	AiConfig        *ai_config;
	AiProviderType   provider_type;
	gchar           *model;        /* resolved, NULL = provider native */
	GHashTable      *chats;        /* id -> Chat */
	GHashTable      *rates;        /* client -> RateWindow */
	guint            busy;
	guint            sweep_id;
};

static void web_extension_init(LrsWebExtensionInterface *iface);
static void function_provider_init(LqlFunctionProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LrsAiModule, lrs_ai_module, LRS_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(LRS_TYPE_WEB_EXTENSION, web_extension_init)
	G_IMPLEMENT_INTERFACE(LQL_TYPE_FUNCTION_PROVIDER, function_provider_init))

static void
turn_free(
	gpointer  data
){
	Turn *turn = data;

	g_string_free(turn->text, TRUE);
	g_free(turn->error);
	g_free(turn);
}

static Turn *
turn_new(
	gboolean      user,
	const gchar  *text
){
	Turn *turn = g_new0(Turn, 1);

	turn->user = user;
	turn->text = g_string_new(text);
	turn->done = user;
	return turn;
}

static Chat *
chat_ref(
	Chat  *chat
){
	g_atomic_int_inc(&chat->ref_count);
	return chat;
}

static void
chat_unref(
	gpointer  data
){
	Chat *chat = data;

	if (!g_atomic_int_dec_and_test(&chat->ref_count))
		return;
	if (chat->timeout_id != 0)
		g_source_remove(chat->timeout_id);
	if (chat->delta_id != 0 && chat->provider != NULL)
		g_signal_handler_disconnect(chat->provider, chat->delta_id);
	g_free(chat->id);
	g_free(chat->query);
	g_ptr_array_unref(chat->pool);
	g_ptr_array_unref(chat->sources);
	g_ptr_array_unref(chat->excerpts);
	g_ptr_array_unref(chat->turns);
	g_list_free_full(chat->messages, g_object_unref);
	g_clear_object(&chat->provider);
	g_clear_object(&chat->cancellable);
	g_free(chat);
}

/* Drops a conversation from the store; an answer in flight is cancelled. */
static void
chat_forget(
	LrsAiModule  *self,
	Chat         *chat
){
	if (chat->cancellable != NULL)
		g_cancellable_cancel(chat->cancellable);
	g_hash_table_remove(self->chats, chat->id);
}

/* Every minute: forget conversations unused for longer than ttl. */
static gboolean
sweep(
	gpointer  user_data
){
	LrsAiModule *self = user_data;
	gint64 now = g_get_monotonic_time();
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, self->chats);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Chat *chat = value;

		if (now - chat->used > self->settings.ttl * G_USEC_PER_SEC) {
			if (chat->cancellable != NULL)
				g_cancellable_cancel(chat->cancellable);
			g_hash_table_iter_remove(&iter);
		}
	}
	return G_SOURCE_CONTINUE;
}

/* Forgets the least recently used conversation (store is full). */
static void
evict_oldest(
	LrsAiModule  *self
){
	GHashTableIter iter;
	gpointer value;
	Chat *oldest = NULL;

	g_hash_table_iter_init(&iter, self->chats);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Chat *chat = value;

		if (oldest == NULL || chat->used < oldest->used)
			oldest = chat;
	}
	if (oldest != NULL)
		chat_forget(self, oldest);
}

/*
 * A new conversation over @pool (a results page, best first), stored
 * under a fresh 128-bit random id. A summary uses the top max_results
 * of the pool; deep research the pages lrs_ai_research_select() picks.
 */
static Chat *
chat_new(
	LrsAiModule  *self,
	const gchar  *query,
	GPtrArray    *pool,
	gboolean      research
){
	Settings *s = &self->settings;
	Chat *chat;
	guint i;

	if ((gint64)g_hash_table_size(self->chats) >= s->max_conversations)
		evict_oldest(self);
	chat = g_new0(Chat, 1);
	chat->ref_count = 1;
	chat->module = self;
	chat->id = lrs_random_token(16);
	chat->query = g_strdup(query);
	chat->pool = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
	for (i = 0; i < pool->len; i++)
		g_ptr_array_add(chat->pool, lrs_result_ref(g_ptr_array_index(pool, i)));
	chat->research = research;
	if (research) {
		chat->sources = lrs_ai_research_select(pool, (guint)s->research_pages, s->research_min_relevance,
		                                       &chat->judged);
		chat->page_chars = s->research_chars;
		chat->max_tokens = s->research_max_tokens;
	} else {
		chat->sources = g_ptr_array_new_with_free_func((GDestroyNotify)lrs_result_unref);
		for (i = 0; i < pool->len && (gint64)i < s->max_results; i++)
			g_ptr_array_add(chat->sources, lrs_result_ref(g_ptr_array_index(pool, i)));
		chat->page_chars = s->page_chars;
		chat->max_tokens = s->max_tokens;
	}
	chat->excerpts = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_set_size(chat->excerpts, chat->sources->len);
	chat->turns = g_ptr_array_new_with_free_func(turn_free);
	chat->used = g_get_monotonic_time();
	g_hash_table_insert(self->chats, chat->id, chat);
	return chat;
}

/* The deep research button's text, e.g. "read the 5 relevant pages". */
static gchar *
research_label(
	LrsAiModule  *self,
	GPtrArray    *pool
){
	gboolean judged = FALSE;
	g_autoptr(GPtrArray) picked = lrs_ai_research_select(pool, (guint)self->settings.research_pages,
	                                                     self->settings.research_min_relevance, &judged);

	if (judged)
		return g_strdup_printf("Deep research: read the %u relevant page%s", picked->len,
		                       picked->len == 1 ? "" : "s");
	return g_strdup_printf("Deep research: read the top %u page%s", picked->len, picked->len == 1 ? "" : "s");
}

/* ------------------------------------------------------------------------ */
/* Rate limit: starts and questions per client per minute                   */
/* ------------------------------------------------------------------------ */

typedef struct
{
	gint64  window;   /* monotonic minute */
	gint64  count;
} RateWindow;

static gboolean
rate_allow(
	LrsAiModule  *self,
	const gchar  *client
){
	gint64 minute = g_get_monotonic_time() / (60 * G_USEC_PER_SEC);
	RateWindow *window = g_hash_table_lookup(self->rates, client);

	if (window == NULL) {
		window = g_new0(RateWindow, 1);
		g_hash_table_insert(self->rates, g_strdup(client), window);
	}
	if (window->window != minute) {
		window->window = minute;
		window->count = 0;
	}
	if (window->count >= self->settings.per_minute)
		return FALSE;
	window->count++;
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* Rendering                                                                */
/* ------------------------------------------------------------------------ */

/* The chat body: turns, the "still answering" poll, the question form. */
static gchar *
render_body(
	LrsAiModule  *self,
	Chat         *chat,
	const gchar  *mount_url
){
	GString *out = g_string_new(NULL);
	guint asked = 0;
	guint i;

	g_string_append_printf(out, "<div class=\"ai-body\" id=\"ai-body-%s\"", chat->id);
	/* while answering, replace ourselves with a fresh copy shortly */
	if (chat->busy)
		g_string_append_printf(out, " hx-get=\"%s/poll?c=%s\" hx-trigger=\"load delay:900ms\" hx-swap=\"outerHTML\"",
		                       mount_url, chat->id);
	g_string_append(out, " aria-live=\"polite\">");

	/* deep research: the pages read, once reading is over */
	if (chat->research && chat->started && chat->pending_fetches == 0) {
		g_string_append_printf(out, "<p class=\"ai-note\">%s</p><ol class=\"ai-sources\">",
		                       chat->judged ? "Read the pages rated relevant:" : "Read the top pages:");
		for (i = 0; i < chat->sources->len; i++) {
			LrsResult *r = g_ptr_array_index(chat->sources, i);
			g_autofree gchar *href = lrs_text_escape_html(r->url);
			g_autofree gchar *title = lrs_text_escape_html(r->title != NULL && r->title[0] != '\0' ?
			                                               r->title : r->url);
			gboolean read = g_ptr_array_index(chat->excerpts, i) != NULL;

			g_string_append_printf(out, "<li><a href=\"%s\" rel=\"noreferrer\">%s</a>"
			                       "<small class=\"%s\">%s</small></li>", href, title,
			                       read ? "ai-read" : "ai-unread", read ? "page read" : "snippet only");
		}
		g_string_append(out, "</ol>");
	}

	for (i = 0; i < chat->turns->len; i++) {
		Turn *turn = g_ptr_array_index(chat->turns, i);

		if (turn->hidden)
			continue;
		if (turn->user) {
			g_autofree gchar *q = lrs_text_escape_html(turn->text->str);

			asked++;
			g_string_append_printf(out, "<div class=\"ai-turn ai-user\">%s</div>", q);
		} else if (turn->error != NULL) {
			g_autofree gchar *e = lrs_text_escape_html(turn->error);

			g_string_append_printf(out, "<div class=\"ai-turn ai-error\">%s</div>", e);
		} else {
			g_autofree gchar *html = lrs_ai_markdown_to_html(turn->text->str, chat->sources);

			g_string_append_printf(out, "<div class=\"ai-turn ai-answer%s\">%s%s</div>",
			                       turn->done ? "" : " ai-pending", html,
			                       turn->done ? "" : "<span class=\"ai-dots\" aria-label=\"thinking\"></span>");
		}
	}

	/* questions are possible once the summary is in */
	if (chat->started && !chat->busy) {
		if ((gint64)asked < self->settings.max_turns)
			g_string_append_printf(out,
				"<form class=\"ai-ask\" hx-post=\"%s/ask\" hx-target=\"#ai-body-%s\" hx-swap=\"outerHTML\">"
				"<input type=\"hidden\" name=\"c\" value=\"%s\">"
				"<input type=\"text\" name=\"message\" maxlength=\"2000\" required autocomplete=\"off\" "
				"placeholder=\"Ask a follow-up\xe2\x80\xa6\" aria-label=\"Ask a follow-up question\">"
				"<button type=\"submit\">Ask</button></form>",
				mount_url, chat->id, chat->id);
		else
			g_string_append(out, "<p class=\"ai-note\">This conversation has reached its question limit.</p>");
		/* a summary can be followed by deep research (a new conversation) */
		if (!chat->research && self->settings.research && self->context != NULL) {
			g_autofree gchar *label = research_label(self, chat->pool);

			g_string_append_printf(out,
				"<form class=\"ai-research\" hx-post=\"%s/research\" hx-target=\"#ai-body-%s\" "
				"hx-swap=\"outerHTML\"><input type=\"hidden\" name=\"c\" value=\"%s\">"
				"<button type=\"submit\">%s</button></form>", mount_url, chat->id, chat->id, label);
		}
	}
	g_string_append(out, "</div>");
	return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------------ */
/* Talking to the model                                                     */
/* ------------------------------------------------------------------------ */

static void answer_next(LrsAiModule *self, Chat *chat);

/* The provider for one conversation: resolved scope, model, policy. */
static GObject *
new_provider(
	LrsAiModule  *self,
	GError      **error
){
	g_autoptr(GObject) provider = NULL;

	provider = ai_provider_factory_new(self->provider_type, self->ai_config, error);
	if (provider == NULL)
		return NULL;
	if (self->model != NULL) {
		if (AI_IS_CLI_CLIENT(provider))
			ai_cli_client_set_model(AI_CLI_CLIENT(provider), self->model);
		else if (AI_IS_CLIENT(provider))
			ai_client_set_model(AI_CLIENT(provider), self->model);
	}
	if (!lrs_ai_policy_apply(provider, self->settings.allow_files, self->settings.workdir, error))
		return NULL;
	return g_steal_pointer(&provider);
}

/* Ends the answer in flight: done, or failed with @error. */
static void
finish_turn(
	LrsAiModule   *self,
	Chat          *chat,
	const gchar   *text,
	const GError  *error
){
	Turn *turn = g_ptr_array_index(chat->turns, chat->turns->len - 1);

	if (chat->timeout_id != 0) {
		g_source_remove(chat->timeout_id);
		chat->timeout_id = 0;
	}
	if (chat->delta_id != 0) {
		g_signal_handler_disconnect(chat->provider, chat->delta_id);
		chat->delta_id = 0;
	}
	if (error != NULL) {
		turn->error = g_strdup_printf("The assistant could not answer: %s", error->message);
		g_message("ai: conversation %.8s: %s", chat->id, error->message);
	} else {
		/* the final text replaces whatever streamed in */
		g_string_assign(turn->text, text != NULL ? text : "");
		chat->messages = g_list_append(chat->messages, ai_message_new_assistant(turn->text->str));
	}
	turn->done = TRUE;
	chat->busy = FALSE;
	g_clear_object(&chat->cancellable);
	self->busy--;
}

static void
on_delta(
	AiStreamable  *streamable,
	const gchar   *text,
	gpointer       user_data
){
	Chat *chat = user_data;
	Turn *turn = g_ptr_array_index(chat->turns, chat->turns->len - 1);

	(void)streamable;
	if (text != NULL)
		g_string_append(turn->text, text);
}

static void
on_answer(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	Chat *chat = user_data;
	LrsAiModule *self = chat->module;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	if (AI_IS_STREAMABLE(source))
		response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &error);
	else
		response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	if (response != NULL)
		text = ai_response_get_text(response);
	if (error != NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		g_clear_error(&error);
		g_set_error(&error, LRS_ERROR, LRS_ERROR_TIMEOUT, "it took longer than %" G_GINT64_FORMAT " s",
		            self->settings.timeout);
	}
	finish_turn(self, chat, text, error);
	chat_unref(chat);
}

static gboolean
on_answer_timeout(
	gpointer  user_data
){
	Chat *chat = user_data;

	chat->timeout_id = 0;
	if (chat->cancellable != NULL)
		g_cancellable_cancel(chat->cancellable);
	return G_SOURCE_REMOVE;
}

/* Sends the conversation so far and collects the next answer. */
static void
answer_next(
	LrsAiModule  *self,
	Chat         *chat
){
	const gchar *system = self->settings.system_prompt[0] != '\0' ? self->settings.system_prompt :
		chat->research ? lrs_ai_research_system_prompt() : lrs_ai_default_system_prompt();
	g_autoptr(GError) error = NULL;

	g_ptr_array_add(chat->turns, turn_new(FALSE, ""));
	g_clear_object(&chat->cancellable);
	if (chat->provider == NULL)
		chat->provider = new_provider(self, &error);
	if (chat->provider == NULL) {
		finish_turn(self, chat, NULL, error);
		return;
	}
	chat->cancellable = g_cancellable_new();
	chat->timeout_id = g_timeout_add_seconds((guint)self->settings.timeout, on_answer_timeout, chat);

	/* no tools, ever: the model answers from the results it was given */
	if (AI_IS_STREAMABLE(chat->provider)) {
		chat->delta_id = g_signal_connect(chat->provider, "delta", G_CALLBACK(on_delta), chat);
		ai_streamable_chat_stream_async(AI_STREAMABLE(chat->provider), chat->messages, system,
		                                (gint)chat->max_tokens, NULL, chat->cancellable,
		                                on_answer, chat_ref(chat));
	} else {
		ai_provider_chat_async(AI_PROVIDER(chat->provider), chat->messages, system,
		                       (gint)chat->max_tokens, NULL, chat->cancellable,
		                       on_answer, chat_ref(chat));
	}
}

/* Builds the grounding prompt once the page excerpts are in. */
static void
begin_summary(
	LrsAiModule  *self,
	Chat         *chat
){
	g_autofree gchar *prompt = chat->research ?
		lrs_ai_build_research_prompt(chat->query, chat->sources, chat->excerpts) :
		lrs_ai_build_prompt(chat->query, chat->sources, chat->excerpts);
	Turn *turn = turn_new(TRUE, prompt);

	turn->hidden = TRUE;
	g_ptr_array_add(chat->turns, turn);
	chat->messages = g_list_append(chat->messages, ai_message_new_user(prompt));
	answer_next(self, chat);
}

typedef struct
{
	Chat   *chat;
	guint   index;
} FetchJob;

static void
on_page_fetched(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	FetchJob *job = user_data;
	Chat *chat = job->chat;
	g_autoptr(LrsExtractResult) page = NULL;
	g_autoptr(GError) error = NULL;

	page = lrs_context_fetch_finish(LRS_CONTEXT(source), result, &error);
	if (page != NULL && page->text != NULL)
		g_ptr_array_index(chat->excerpts, job->index) =
			lrs_text_truncate(page->text, (glong)chat->page_chars);
	else if (error != NULL)
		g_debug("ai: page %u not read: %s", job->index + 1, error->message);
	if (--chat->pending_fetches == 0) {
		if (!g_cancellable_is_cancelled(chat->cancellable)) {
			begin_summary(chat->module, chat);
		} else {
			/* forgotten while reading pages: no answer was started */
			chat->busy = FALSE;
			chat->module->busy--;
			g_clear_object(&chat->cancellable);
		}
	}
	chat_unref(chat);
	g_free(job);
}

/* Starts the summary: reads the top pages first when configured; deep
 * research reads every one of its sources. */
static void
start_summary(
	LrsAiModule  *self,
	Chat         *chat
){
	guint pages = chat->research ? chat->sources->len :
		(guint)MIN(self->settings.read_pages, (gint64)chat->sources->len);
	guint i;

	chat->started = TRUE;
	chat->busy = TRUE;
	self->busy++;
	if (pages == 0 || self->context == NULL) {
		begin_summary(self, chat);
		return;
	}
	/* the fetches share the conversation's cancellable until the answer
	 * starts; begin_summary() replaces it with the answer's own */
	chat->cancellable = g_cancellable_new();
	chat->pending_fetches = pages;
	for (i = 0; i < pages; i++) {
		LrsResult *r = g_ptr_array_index(chat->sources, i);
		FetchJob *job = g_new0(FetchJob, 1);

		job->chat = chat_ref(chat);
		job->index = i;
		lrs_context_fetch_async(self->context, r->url, chat->cancellable, on_page_fetched, job);
	}
}

/* ------------------------------------------------------------------------ */
/* LrsWebExtension                                                          */
/* ------------------------------------------------------------------------ */

static const gchar *
get_mount(
	LrsWebExtension  *ext
){
	(void)ext;
	return "ai";
}

static gchar *
render_panel(
	LrsWebExtension    *ext,
	LrsSearchResponse  *response,
	LrsWebRequest      *page
){
	LrsAiModule *self = LRS_AI_MODULE(ext);
	GString *out;
	Chat *chat;
	g_autofree gchar *label = NULL;

	/* confidential results are never sent to the AI provider */
	if (response->results->len == 0 || response->redirect != NULL || response->query->confidential)
		return NULL;

	/* a conversation over a snapshot of the results */
	chat = chat_new(self, response->query->text, response->results, FALSE);

	label = g_strdup_printf("%s%s%s", ai_provider_type_to_string(self->provider_type),
	                        self->model != NULL ? " \xc2\xb7 " : "", self->model != NULL ? self->model : "");
	out = g_string_new(NULL);
	{
		g_autofree gchar *label_html = lrs_text_escape_html(label);

		g_string_append_printf(out,
			"<section class=\"ai-panel\" aria-label=\"AI summary\">"
			"<header><span class=\"ai-badge\">AI</span><span class=\"ai-title\">Summary</span>"
			"<small>%s</small></header>", label_html);
	}
	/* the start form: submitted on load (auto_summary) or by the button;
	 * with deep research beside it, either replaces both */
	g_string_append_printf(out, "<div class=\"ai-actions\" id=\"ai-actions-%s\">", chat->id);
	g_string_append_printf(out,
		"<form class=\"ai-start\" hx-post=\"%s/start\" hx-target=\"#ai-actions-%s\" hx-swap=\"outerHTML\"%s>"
		"<input type=\"hidden\" name=\"c\" value=\"%s\">",
		page->mount_url, chat->id, self->settings.auto_summary ? " hx-trigger=\"load\"" : "", chat->id);
	if (self->settings.auto_summary)
		g_string_append(out, "<p class=\"ai-note\">Reading the results\xe2\x80\xa6<span class=\"ai-dots\"></span></p>");
	else
		g_string_append_printf(out, "<button type=\"submit\" class=\"ai-go\">Summarize %u results with AI</button>",
		                       chat->sources->len);
	g_string_append(out, "</form>");
	if (self->settings.research && !self->settings.auto_summary && self->context != NULL) {
		g_autofree gchar *research = research_label(self, chat->pool);

		g_string_append_printf(out,
			"<form class=\"ai-research\" hx-post=\"%s/research\" hx-target=\"#ai-actions-%s\" "
			"hx-swap=\"outerHTML\"><input type=\"hidden\" name=\"c\" value=\"%s\">"
			"<button type=\"submit\">%s</button></form>", page->mount_url, chat->id, chat->id, research);
	}
	g_string_append(out, "</div><noscript><p class=\"ai-note\">The assistant needs JavaScript (htmx).</p></noscript>"
	                     "<footer>AI-generated from these results; check the cited sources.</footer></section>");
	return g_string_free(out, FALSE);
}

static gchar *
get_css(
	LrsWebExtension  *ext
){
	(void)ext;
	return g_strdup(
		".ai-panel { padding: 1rem 1.1rem; border: 1px solid var(--accent-line); border-radius: 1rem;"
		" background: linear-gradient(160deg, var(--accent-soft), transparent 12rem), var(--mantle); }\n"
		".ai-panel header { display: flex; align-items: center; gap: 0.5rem; margin-bottom: 0.6rem; }\n"
		".ai-panel header small { margin-left: auto; color: var(--overlay1); font-size: 0.72rem; }\n"
		".ai-badge { padding: 0.05rem 0.45rem; border-radius: 0.4rem; font-size: 0.7rem; font-weight: 800;"
		" color: var(--crust); background: var(--accent); letter-spacing: 0.06em; }\n"
		".ai-title { font-weight: 700; }\n"
		".ai-panel footer { margin-top: 0.7rem; font-size: 0.72rem; color: var(--overlay1); }\n"
		".ai-go { width: 100%; padding: 0.55rem 1rem; font: inherit; font-weight: 600; cursor: pointer;"
		" color: var(--crust); background: var(--accent); border: 0; border-radius: 999px; }\n"
		".ai-go:hover { filter: brightness(1.08); }\n"
		".ai-note { margin: 0; color: var(--subtext0); font-size: 0.9rem; }\n"
		".ai-turn { margin: 0 0 0.7rem; font-size: 0.93rem; line-height: 1.6; color: var(--subtext1); }\n"
		".ai-turn p, .ai-turn ul, .ai-turn ol { margin: 0 0 0.5rem; }\n"
		".ai-turn ul, .ai-turn ol { padding-left: 1.2rem; }\n"
		".ai-turn h4 { margin: 0.6rem 0 0.3rem; font-size: 0.95rem; color: var(--text); }\n"
		".ai-turn strong { color: var(--text); }\n"
		".ai-turn pre { overflow-x: auto; padding: 0.5rem 0.7rem; border-radius: 0.5rem; background: var(--crust); }\n"
		".ai-turn code { font-size: 0.85em; }\n"
		".ai-user { margin-left: 2rem; padding: 0.45rem 0.75rem; border-radius: 0.8rem 0.8rem 0.2rem 0.8rem;"
		" color: var(--text); background: var(--surface0); }\n"
		".ai-error { color: var(--red); }\n"
		"a.ai-cite { display: inline-block; min-width: 1.15rem; margin: 0 0.1rem; padding: 0 0.3rem;"
		" border-radius: 999px; font-size: 0.7rem; font-weight: 700; line-height: 1.35; text-align: center;"
		" vertical-align: 0.15em; color: var(--crust); background: var(--accent); text-decoration: none; }\n"
		"a.ai-cite:hover { filter: brightness(1.1); text-decoration: none; }\n"
		".ai-dots::after { content: \"\\2026\"; display: inline-block; margin-left: 0.2rem;"
		" animation: ai-pulse 1.2s ease-in-out infinite; color: var(--accent); }\n"
		"@keyframes ai-pulse { 50% { opacity: 0.25; } }\n"
		"@media (prefers-reduced-motion: reduce) { .ai-dots::after { animation: none; } }\n"
		".ai-ask { display: flex; gap: 0.4rem; margin-top: 0.4rem; }\n"
		".ai-ask input[type=\"text\"] { flex: 1; min-width: 0; padding: 0.45rem 0.8rem; font: inherit;"
		" font-size: 0.9rem; color: var(--text); background: var(--surface0); border: 1px solid var(--surface1);"
		" border-radius: 999px; }\n"
		".ai-ask input[type=\"text\"]:focus { outline: none; border-color: var(--accent);"
		" box-shadow: 0 0 0 3px var(--accent-soft); }\n"
		".ai-ask button { padding: 0 0.9rem; font: inherit; font-weight: 600; cursor: pointer;"
		" color: var(--crust); background: var(--accent); border: 0; border-radius: 999px; }\n"
		".ai-actions { display: flex; flex-direction: column; gap: 0.45rem; }\n"
		".ai-research { margin-top: 0.5rem; }\n"
		".ai-actions .ai-research { margin-top: 0; }\n"
		".ai-research button { width: 100%; padding: 0.5rem 1rem; font: inherit; font-weight: 600;"
		" cursor: pointer; color: var(--accent); background: transparent; border: 1px solid var(--accent-line);"
		" border-radius: 999px; }\n"
		".ai-research button:hover { background: var(--accent-soft); }\n"
		".ai-sources { margin: 0.2rem 0 0.8rem; padding-left: 1.4rem; font-size: 0.85rem; }\n"
		".ai-sources li { margin: 0.15rem 0; }\n"
		".ai-sources small { margin-left: 0.4rem; font-size: 0.72rem; }\n"
		".ai-sources .ai-read { color: var(--green); }\n"
		".ai-sources .ai-unread { color: var(--overlay1); }\n");
}

/* Finds the conversation named by the request, refreshing its use time. */
static Chat *
lookup_chat(
	LrsAiModule    *self,
	LrsWebRequest  *request
){
	const gchar *id = lrs_web_request_get_param(request, "c");
	Chat *chat = id != NULL ? g_hash_table_lookup(self->chats, id) : NULL;

	if (chat != NULL)
		chat->used = g_get_monotonic_time();
	return chat;
}

static LrsWebReply *
reply_note(
	guint         status,
	const gchar  *text
){
	g_autofree gchar *escaped = lrs_text_escape_html(text);
	g_autofree gchar *html = g_strdup_printf("<p class=\"ai-note\">%s</p>", escaped);

	return lrs_web_reply_new(status, NULL, html);
}

/* Answers start, poll and ask; everything else is 404. */
static LrsWebReply *
dispatch(
	LrsAiModule    *self,
	LrsWebRequest  *request
){
	gboolean post = g_strcmp0(request->method, "POST") == 0;
	Chat *chat = lookup_chat(self, request);

	if (chat == NULL)
		return reply_note(404, "This conversation has expired; search again to start a new one.");

	if (g_strcmp0(request->action, "poll") == 0) {
		g_autofree gchar *body = render_body(self, chat, request->mount_url);

		return lrs_web_reply_new_html(body);
	}
	if (!post)
		return reply_note(405, "Use POST.");

	/* deep research: a new conversation over this one's results */
	if (g_strcmp0(request->action, "research") == 0) {
		Chat *research;
		g_autofree gchar *body = NULL;

		if (!self->settings.research || self->context == NULL)
			return reply_note(404, "Deep research is turned off.");
		if (!rate_allow(self, request->client))
			return reply_note(429, "Too many questions from this address; try again in a minute.");
		if ((gint64)self->busy >= self->settings.max_busy)
			return reply_note(503, "The assistant is busy with other answers; try again shortly.");
		research = chat_new(self, chat->query, chat->pool, TRUE);
		start_summary(self, research);
		body = render_body(self, research, request->mount_url);
		return lrs_web_reply_new_html(body);
	}

	if (g_strcmp0(request->action, "start") == 0 || g_strcmp0(request->action, "ask") == 0) {
		gboolean ask = g_strcmp0(request->action, "ask") == 0;
		const gchar *message = lrs_web_request_get_param(request, "message");

		/* starting twice (a double click) just shows the conversation */
		if (!ask && chat->started) {
			g_autofree gchar *body = render_body(self, chat, request->mount_url);

			return lrs_web_reply_new_html(body);
		}
		if (ask && (!chat->started || chat->busy))
			return reply_note(409, "Wait for the current answer first.");
		if (ask && (message == NULL || message[strspn(message, " \t\r\n")] == '\0' || strlen(message) > 2000))
			return reply_note(400, "Ask a question of up to 2000 characters.");
		if (!rate_allow(self, request->client))
			return reply_note(429, "Too many questions from this address; try again in a minute.");
		if ((gint64)self->busy >= self->settings.max_busy)
			return reply_note(503, "The assistant is busy with other answers; try again shortly.");

		if (ask) {
			g_autofree gchar *question = g_strstrip(g_strdup(message));
			guint asked = 0;
			guint i;

			for (i = 0; i < chat->turns->len; i++)
				asked += ((Turn *)g_ptr_array_index(chat->turns, i))->user &&
				         !((Turn *)g_ptr_array_index(chat->turns, i))->hidden;
			if ((gint64)asked >= self->settings.max_turns)
				return reply_note(429, "This conversation has reached its question limit.");
			g_ptr_array_add(chat->turns, turn_new(TRUE, question));
			chat->messages = g_list_append(chat->messages, ai_message_new_user(question));
			chat->busy = TRUE;
			self->busy++;
			answer_next(self, chat);
		} else {
			start_summary(self, chat);
		}
		{
			g_autofree gchar *body = render_body(self, chat, request->mount_url);

			return lrs_web_reply_new_html(body);
		}
	}
	return reply_note(404, "Unknown action.");
}

static void
handle_async(
	LrsWebExtension      *ext,
	LrsWebRequest        *request,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = g_task_new(ext, cancellable, callback, user_data);

	/* every action answers at once; the model's work continues behind it */
	g_task_return_pointer(task, dispatch(LRS_AI_MODULE(ext), request), (GDestroyNotify)lrs_web_reply_unref);
}

static LrsWebReply *
handle_finish(
	LrsWebExtension  *ext,
	GAsyncResult     *result,
	GError          **error
){
	(void)ext;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
web_extension_init(LrsWebExtensionInterface *iface)
{
	iface->get_mount = get_mount;
	iface->render_panel = render_panel;
	iface->get_css = get_css;
	iface->handle_async = handle_async;
	iface->handle_finish = handle_finish;
}

/* ------------------------------------------------------------------------ */
/* LQL functions                                                            */
/* ------------------------------------------------------------------------ */

/*
 * Batch functions: one model request per stage for all its rows (up to
 * lql.max_model_rows), answered as a JSON array with one string per row:
 *
 *   ai_summarize([text])        String  a one-sentence summary of the row
 *                                       (or of text, when given)
 *   ai_ask(question[, text])    String  a short answer to the question about
 *                                       the row (or about text)
 *
 * No tools, no files: the model sees only the rows. Rows of a confidential
 * search are refused, as the summary panel refuses confidential results.
 */

#define LQL_SYSTEM_PROMPT \
	"You fill one column of a data table. You get numbered items and a task. " \
	"Answer with only a JSON array of strings, one per item, in the items' order, " \
	"and nothing else: no prose, no code fence."

typedef enum
{
	AI_LQL_SUMMARIZE = 0,
	AI_LQL_ASK
} AiLqlKind;

typedef struct
{
	LrsAiModule  *self;     /* a reference, for the life of the function */
	AiLqlKind     kind;
} AiLqlFunction;

typedef struct
{
	LqlBatchCall  *call;
	GObject       *provider;
	GList         *messages;
} AiLqlCall;

static void
ai_lql_function_free(
	gpointer  data
){
	AiLqlFunction *f = data;

	g_object_unref(f->self);
	g_free(f);
}

static void
ai_lql_call_free(
	AiLqlCall  *ac
){
	lql_batch_call_unref(ac->call);
	g_clear_object(&ac->provider);
	g_list_free_full(ac->messages, g_object_unref);
	g_free(ac);
}

/* The model's answer as one value per row: the JSON array in @text (any
 * text around it is ignored), which must have exactly @n items. */
static GPtrArray *
parse_column(
	const gchar  *text,
	guint         n,
	GError      **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *json = NULL;
	GPtrArray *values;
	const gchar *start = text != NULL ? strchr(text, '[') : NULL;
	const gchar *end = text != NULL ? strrchr(text, ']') : NULL;
	JsonArray *array;
	guint i;

	if (start == NULL || end == NULL || end < start) {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_EVALUATION, "the model did not answer with a JSON array");
		return NULL;
	}
	json = g_strndup(start, (gsize)(end - start + 1));
	if (!json_parser_load_from_data(parser, json, -1, NULL) ||
	    !JSON_NODE_HOLDS_ARRAY(json_parser_get_root(parser))) {
		g_set_error_literal(error, LQL_ERROR, LQL_ERROR_EVALUATION, "the model's answer is not a valid JSON array");
		return NULL;
	}
	array = json_node_get_array(json_parser_get_root(parser));
	if (json_array_get_length(array) != n) {
		g_set_error(error, LQL_ERROR, LQL_ERROR_EVALUATION, "the model answered %u items for %u rows",
		            json_array_get_length(array), n);
		return NULL;
	}
	values = g_ptr_array_new_with_free_func((GDestroyNotify)lql_value_unref);
	for (i = 0; i < n; i++) {
		JsonNode *item = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
			g_ptr_array_add(values, lql_value_new_string(json_node_get_string(item)));
		else if (JSON_NODE_HOLDS_NULL(item))
			g_ptr_array_add(values, lql_value_new_null());
		else
			g_ptr_array_add(values, lql_value_new_string_take(json_to_string(item, FALSE)));
	}
	return values;
}

static void
on_lql_answer(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	AiLqlCall *ac = user_data;
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GPtrArray) values = NULL;
	g_autofree gchar *text = NULL;
	GError *error = NULL;

	response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	if (response != NULL) {
		text = ai_response_get_text(response);
		values = parse_column(text, lql_batch_call_get_n_rows(ac->call), &error);
	}
	if (values != NULL)
		lql_batch_call_return_values(ac->call, values);
	else
		lql_batch_call_return_error(ac->call, error);
	ai_lql_call_free(ac);
}

/* One row's text for the prompt: the text argument when given, the row
 * otherwise. */
static gchar *
item_text(
	LqlBatchCall  *call,
	guint          row,
	guint          text_arg
){
	LqlValue *text = lql_batch_call_get_n_args(call) > text_arg ? lql_batch_call_get_arg(call, row, text_arg) : NULL;

	if (text != NULL && !lql_value_is_null(text))
		return lql_value_to_string(text);
	return lrs_lql_describe_row(lql_batch_call_get_row(call, row), 600);
}

static void
ai_lql_batch(
	LqlBatchCall  *call,
	gpointer       user_data
){
	AiLqlFunction *f = user_data;
	LrsAiModule *self = f->self;
	g_autoptr(GString) prompt = g_string_new(NULL);
	GError *error = NULL;
	AiLqlCall *ac;
	guint n = lql_batch_call_get_n_rows(call);
	guint i;

	if (!lrs_lql_check_model_call(call, "the AI provider", &error)) {
		lql_batch_call_return_error(call, error);
		return;
	}
	if (n == 0) {
		g_autoptr(GPtrArray) none = g_ptr_array_new();

		lql_batch_call_return_values(call, none);
		return;
	}

	/* the task, then the items */
	if (f->kind == AI_LQL_SUMMARIZE)
		g_string_append(prompt, "Task: summarize each item in one plain sentence of at most 30 words.\n\n");
	else
		g_string_append_printf(prompt, "Task: answer this question for each item in at most 40 words, from "
		                       "the item alone; answer \"unknown\" when the item does not say.\n"
		                       "Question: %s\n\n", lql_value_get_string(lql_batch_call_get_arg(call, 0, 0)));
	g_string_append_printf(prompt, "Items (%u):\n", n);
	for (i = 0; i < n; i++) {
		g_autofree gchar *text = item_text(call, i, f->kind == AI_LQL_SUMMARIZE ? 0 : 1);

		g_string_append_printf(prompt, "[%u]\n%s\n\n", i + 1, text);
	}

	ac = g_new0(AiLqlCall, 1);
	ac->call = lql_batch_call_ref(call);
	ac->provider = new_provider(self, &error);
	if (ac->provider == NULL) {
		lql_batch_call_return_error(call, error);
		ai_lql_call_free(ac);
		return;
	}
	ac->messages = g_list_append(NULL, ai_message_new_user(prompt->str));
	/* no tools, ever: the model answers from the rows alone */
	ai_provider_chat_async(AI_PROVIDER(ac->provider), ac->messages, LQL_SYSTEM_PROMPT,
	                       (gint)self->settings.max_tokens, NULL, lql_batch_call_get_cancellable(call),
	                       on_lql_answer, ac);
}

static LqlFunction *
ai_lql_function_new(
	LrsAiModule  *self,
	AiLqlKind     kind
){
	static const LqlValueType summarize_args[] = { LQL_VALUE_TYPE_ANY };
	static const LqlValueType ask_args[] = { LQL_VALUE_TYPE_STRING, LQL_VALUE_TYPE_ANY };
	AiLqlFunction *data = g_new0(AiLqlFunction, 1);
	LqlFunction *f;

	data->self = g_object_ref(self);
	data->kind = kind;
	if (kind == AI_LQL_SUMMARIZE) {
		f = lql_function_new_batch("ai_summarize", LQL_VALUE_TYPE_STRING, ai_lql_batch, data, ai_lql_function_free);
		lql_function_set_arguments(f, 0, 1, summarize_args, 1);
		lql_function_set_doc(f, "ai_summarize([text]) -> String",
		                     "a one-sentence summary of the row (title, URL, snippet), or of text");
	} else {
		f = lql_function_new_batch("ai_ask", LQL_VALUE_TYPE_STRING, ai_lql_batch, data, ai_lql_function_free);
		lql_function_set_arguments(f, 1, 2, ask_args, 2);
		lql_function_set_doc(f, "ai_ask(question: String[, text]) -> String",
		                     "a short answer to the question about the row, or about text");
	}
	lql_function_set_category(f, "ai");
	lql_function_set_flags(f, LQL_FUNCTION_FLAG_NEEDS_ROW | LQL_FUNCTION_FLAG_VOLATILE);
	if (self->context != NULL)
		lql_function_set_max_rows(f, (guint)lrs_config_get_int(lrs_context_get_config(self->context),
		                                                         "lql.max_model_rows"));
	return f;
}

static GPtrArray *
get_functions(
	LqlFunctionProvider  *provider
){
	LrsAiModule *self = LRS_AI_MODULE(provider);
	GPtrArray *functions = g_ptr_array_new_with_free_func((GDestroyNotify)lql_function_unref);

	if (self->context == NULL)
		return functions;
	g_ptr_array_add(functions, ai_lql_function_new(self, AI_LQL_SUMMARIZE));
	g_ptr_array_add(functions, ai_lql_function_new(self, AI_LQL_ASK));
	return functions;
}

static void
function_provider_init(LqlFunctionProviderInterface *iface)
{
	iface->get_functions = get_functions;
}

/* ------------------------------------------------------------------------ */
/* LrsModule                                                                */
/* ------------------------------------------------------------------------ */

/* Reads an integer member within [min, max]; FALSE with an error if not. */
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
		            "modules.ai.%s must be an integer from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT,
		            key, min, max);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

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
	g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai.%s must be true or false", key);
	return FALSE;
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
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai.%s must be a number from 0 to 1", key);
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

static gboolean
lrs_ai_module_configure(
	LrsModule    *module,
	YamlMapping  *config,
	GError      **error
){
	LrsAiModule *self = LRS_AI_MODULE(module);
	static const gchar * const known[] = {
		"enabled", "provider", "model", "app", "ai_config", "allow_files", "allow_public",
		"auto_summary", "max_results", "read_pages", "page_chars", "max_tokens", "timeout", "ttl",
		"max_conversations", "max_turns", "per_minute", "max_busy", "system_prompt", "workdir",
		"research", "research_pages", "research_chars", "research_min_relevance", "research_max_tokens", NULL
	};
	Settings s = { 0 };
	g_autoptr(GList) members = NULL;
	GList *l;

	settings_defaults(&s);
	if (config != NULL) {
		/* an unknown key is a typo the operator wants to hear about */
		members = yaml_mapping_get_members(config);
		for (l = members; l != NULL; l = l->next) {
			if (!g_strv_contains(known, l->data)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai: unknown key '%s'",
				            (const gchar *)l->data);
				settings_clear(&s);
				return FALSE;
			}
		}
		read_string(config, "provider", &s.provider);
		read_string(config, "model", &s.model);
		read_string(config, "app", &s.app);
		read_string(config, "ai_config", &s.ai_config);
		read_string(config, "system_prompt", &s.system_prompt);
		read_string(config, "workdir", &s.workdir);
		if (!read_bool(config, "allow_files", &s.allow_files, error) ||
		    !read_bool(config, "allow_public", &s.allow_public, error) ||
		    !read_bool(config, "auto_summary", &s.auto_summary, error) ||
		    !read_int(config, "max_results", 1, 30, &s.max_results, error) ||
		    !read_int(config, "read_pages", 0, 10, &s.read_pages, error) ||
		    !read_int(config, "page_chars", 200, 50000, &s.page_chars, error) ||
		    !read_int(config, "max_tokens", 64, 32000, &s.max_tokens, error) ||
		    !read_int(config, "timeout", 5, 1800, &s.timeout, error) ||
		    !read_int(config, "ttl", 60, 86400, &s.ttl, error) ||
		    !read_int(config, "max_conversations", 1, 10000, &s.max_conversations, error) ||
		    !read_int(config, "max_turns", 1, 200, &s.max_turns, error) ||
		    !read_int(config, "per_minute", 1, 1000, &s.per_minute, error) ||
		    !read_int(config, "max_busy", 1, 100, &s.max_busy, error) ||
		    !read_bool(config, "research", &s.research, error) ||
		    !read_int(config, "research_pages", 1, 20, &s.research_pages, error) ||
		    !read_int(config, "research_chars", 500, 50000, &s.research_chars, error) ||
		    !read_probability(config, "research_min_relevance", &s.research_min_relevance, error) ||
		    !read_int(config, "research_max_tokens", 64, 32000, &s.research_max_tokens, error)) {
			settings_clear(&s);
			return FALSE;
		}
	}
	settings_clear(&self->settings);
	self->settings = s;
	return TRUE;
}

static gboolean
lrs_ai_module_activate(
	LrsModule   *module,
	LrsContext  *context,
	GError     **error
){
	LrsAiModule *self = LRS_AI_MODULE(module);
	Settings *s = &self->settings;
	g_autoptr(GObject) probe = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *model = NULL;

	/* AI costs money and sends results to a third party: a public
	 * instance must say it wants that */
	if (lrs_config_get_bool(lrs_context_get_config(context), "server.public") && !s->allow_public) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
		            "the AI module does not run on a server.public instance unless "
		            "modules.ai.allow_public is true");
		return FALSE;
	}

	/* ai-glib configuration: its usual files, then modules.ai.ai_config */
	g_clear_object(&self->ai_config);
	self->ai_config = ai_config_new();
	if (s->ai_config[0] != '\0' && !ai_config_load_from_file(self->ai_config, s->ai_config, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai.ai_config: %s", local->message);
		return FALSE;
	}

	/* the provider and model the app scope (ai-tui) uses, unless overridden */
	if (!ai_provider_factory_resolve_defaults(self->ai_config, s->app,
	                                          s->provider[0] != '\0' ? s->provider : "default",
	                                          s->model[0] != '\0' ? s->model : "default",
	                                          &self->provider_type, &model, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai: %s", local->message);
		return FALSE;
	}
	g_free(self->model);
	self->model = g_steal_pointer(&model);

	/* agent CLIs run in a private empty directory */
	if (s->workdir[0] == '\0') {
		g_free(s->workdir);
		s->workdir = g_build_filename(g_get_user_runtime_dir(), "libresearch", "ai-empty", NULL);
	}
	if (g_mkdir_with_parents(s->workdir, 0700) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "modules.ai: cannot create %s", s->workdir);
		return FALSE;
	}

	/* refuse now, not at the first question, a provider the file policy
	 * cannot hold */
	probe = new_provider(self, error);
	if (probe == NULL)
		return FALSE;

	self->context = context;
	self->sweep_id = g_timeout_add_seconds(60, sweep, self);
	g_message("ai: using %s%s%s for summaries%s", ai_provider_type_to_string(self->provider_type),
	          self->model != NULL ? " / " : "", self->model != NULL ? self->model : "",
	          s->allow_files ? " (local file access allowed)" : "");
	return TRUE;
}

static void
lrs_ai_module_deactivate(
	LrsModule  *module
){
	LrsAiModule *self = LRS_AI_MODULE(module);
	GHashTableIter iter;
	gpointer value;

	if (self->sweep_id != 0) {
		g_source_remove(self->sweep_id);
		self->sweep_id = 0;
	}
	g_hash_table_iter_init(&iter, self->chats);
	while (g_hash_table_iter_next(&iter, NULL, &value)) {
		Chat *chat = value;

		if (chat->cancellable != NULL)
			g_cancellable_cancel(chat->cancellable);
	}
	g_hash_table_remove_all(self->chats);
	self->context = NULL;
}

static void
lrs_ai_module_finalize(GObject *object)
{
	LrsAiModule *self = LRS_AI_MODULE(object);

	if (self->sweep_id != 0)
		g_source_remove(self->sweep_id);
	g_hash_table_unref(self->chats);
	g_hash_table_unref(self->rates);
	g_clear_object(&self->ai_config);
	g_free(self->model);
	settings_clear(&self->settings);
	G_OBJECT_CLASS(lrs_ai_module_parent_class)->finalize(object);
}

static void
lrs_ai_module_class_init(LrsAiModuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = lrs_ai_module_finalize;
	LRS_MODULE_CLASS(klass)->configure = lrs_ai_module_configure;
	LRS_MODULE_CLASS(klass)->activate = lrs_ai_module_activate;
	LRS_MODULE_CLASS(klass)->deactivate = lrs_ai_module_deactivate;
}

static void
lrs_ai_module_init(LrsAiModule *self)
{
	lrs_module_set_info(LRS_MODULE(self), "ai",
	                    "AI summaries of search results and follow-up chat (ai-glib)", LRS_VERSION_STRING);
	/* installing the module never turns it on: modules.ai.enabled: true */
	lrs_module_set_opt_in(LRS_MODULE(self), TRUE);
	settings_defaults(&self->settings);
	self->chats = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, chat_unref);
	self->rates = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

