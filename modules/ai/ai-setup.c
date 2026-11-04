/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-setup.c - what every ai-glib module shares: config, provider, answers */

#include "ai-setup.h"
#include "ai-policy.h"

#include <string.h>

/*
 * Compiled into every module that links ai-glib (ai.so, research.so), and
 * linked once into test-ai and test-research:
 *
 *   LrsAiSetup            the provider and model a module's app scope
 *                         resolves to (apps.ai-tui unless overridden), and
 *                         the file policy every provider gets (ai-policy.c)
 *   lrs_ai_answer_async   one answer with no tools: streamed when the
 *                         provider streams, cancelled after a timeout
 *   lrs_ai_config_read_*  a module's settings, with errors naming the key
 *                         as "modules.<name>.<key>"
 */

/* ------------------------------------------------------------------------ */
/* LrsAiSetup                                                               */
/* ------------------------------------------------------------------------ */

/**
 * lrs_ai_setup_init:
 * @setup: (out caller-allocates): the setup to fill; cleared first
 * @section: the module's config section, for errors ("modules.research")
 * @ai_config_path: an extra ai-glib config file, "" for none
 * @app: the ai-glib app scope whose defaults apply ("ai-tui")
 * @provider: a provider name, "" for the scope's default
 * @model: a model name, "" for the scope's default
 * @allow_files: whether agent CLIs may read and write local files
 * @workdir: the agent CLIs' working directory, "" for a private empty one
 *   under $XDG_RUNTIME_DIR/libresearch
 * @error: return location for a #GError
 *
 * Resolves the provider and model, creates the working directory, and
 * builds one provider to refuse now, not at the first question, a
 * provider the file policy cannot hold.
 *
 * Returns: %TRUE when @setup is ready
 */
gboolean
lrs_ai_setup_init(
	LrsAiSetup   *setup,
	const gchar  *section,
	const gchar  *ai_config_path,
	const gchar  *app,
	const gchar  *provider,
	const gchar  *model,
	gboolean      allow_files,
	const gchar  *workdir,
	GError      **error
){
	g_autoptr(GError) local = NULL;
	g_autoptr(GObject) probe = NULL;
	g_autofree gchar *resolved = NULL;

	lrs_ai_setup_clear(setup);
	setup->section = g_strdup(section);
	setup->allow_files = allow_files;

	/* ai-glib configuration: its usual files, then the module's own */
	setup->ai_config = ai_config_new();
	if (ai_config_path != NULL && ai_config_path[0] != '\0' &&
	    !ai_config_load_from_file(setup->ai_config, ai_config_path, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.ai_config: %s", section, local->message);
		return FALSE;
	}

	/* the provider and model the app scope uses, unless overridden */
	if (!ai_provider_factory_resolve_defaults(setup->ai_config, app,
	                                          provider != NULL && provider[0] != '\0' ? provider : "default",
	                                          model != NULL && model[0] != '\0' ? model : "default",
	                                          &setup->provider_type, &resolved, &local)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: %s", section, local->message);
		return FALSE;
	}
	setup->model = g_steal_pointer(&resolved);

	/* agent CLIs run in a private empty directory */
	if (workdir != NULL && workdir[0] != '\0')
		setup->workdir = g_strdup(workdir);
	else
		setup->workdir = g_build_filename(g_get_user_runtime_dir(), "libresearch", "ai-empty", NULL);
	if (g_mkdir_with_parents(setup->workdir, 0700) != 0) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: cannot create %s", section, setup->workdir);
		return FALSE;
	}

	probe = lrs_ai_setup_new_provider(setup, error);
	return probe != NULL;
}

/**
 * lrs_ai_setup_clear:
 * @setup: a setup
 *
 * Frees what @setup holds and zeroes it; safe on a zeroed setup.
 */
void
lrs_ai_setup_clear(
	LrsAiSetup  *setup
){
	g_free(setup->section);
	g_clear_object(&setup->ai_config);
	g_free(setup->model);
	g_free(setup->workdir);
	memset(setup, 0, sizeof *setup);
}

/**
 * lrs_ai_setup_new_provider:
 * @setup: an initialised setup
 * @error: return location for a #GError
 *
 * A new provider object with the resolved model and the file policy
 * applied (lrs_ai_policy_apply()).
 *
 * Returns: (transfer full) (nullable): the provider, %NULL on error
 */
GObject *
lrs_ai_setup_new_provider(
	const LrsAiSetup  *setup,
	GError           **error
){
	g_autoptr(GObject) provider = NULL;

	g_return_val_if_fail(setup->ai_config != NULL, NULL);
	provider = ai_provider_factory_new(setup->provider_type, setup->ai_config, error);
	if (provider == NULL)
		return NULL;
	if (setup->model != NULL) {
		if (AI_IS_CLI_CLIENT(provider))
			ai_cli_client_set_model(AI_CLI_CLIENT(provider), setup->model);
		else if (AI_IS_CLIENT(provider))
			ai_client_set_model(AI_CLIENT(provider), setup->model);
	}
	if (!lrs_ai_policy_apply(provider, setup->allow_files, setup->workdir, error))
		return NULL;
	return (GObject *)g_steal_pointer(&provider);
}

/* TRUE when every address @host names is loopback or private (not
 * globally routable): this machine or its own network. Literals are
 * checked as they are; names are resolved once (activation time). */
static gboolean
host_is_local(
	const gchar  *host
){
	g_autoptr(GInetAddress) literal = NULL;
	g_autoptr(GResolver) resolver = NULL;
	GList *addresses;
	GList *l;
	gboolean local = TRUE;

	if (host == NULL || host[0] == '\0')
		return FALSE;
	if (g_ascii_strcasecmp(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost"))
		return TRUE;
	literal = g_inet_address_new_from_string(host);
	if (literal != NULL)
		return !lrs_ip_is_public(literal);
	resolver = g_resolver_get_default();
	addresses = g_resolver_lookup_by_name(resolver, host, NULL, NULL);
	if (addresses == NULL)
		return FALSE;
	for (l = addresses; l != NULL; l = l->next)
		local = local && !lrs_ip_is_public(G_INET_ADDRESS(l->data));
	g_resolver_free_addresses(addresses);
	return local;
}

/**
 * lrs_ai_setup_is_local:
 * @setup: an initialised setup
 * @out_reason: (out) (optional) (transfer full): why it is not local
 *
 * Whether the provider runs on this machine or its own network, for
 * local_only: an HTTP provider (Ollama, an OpenAI-compatible server, the
 * OpenAI client pointed elsewhere) whose base URL (ai-glib's, including
 * OLLAMA_HOST) is localhost or a loopback or private address, with a
 * model that is not an Ollama cloud model ("...:cloud", "...-cloud",
 * which Ollama forwards to its hosted service). Agent CLIs and the
 * hosted APIs (Claude, Gemini, Grok) are never local.
 *
 * Returns: %TRUE if nothing the model is sent leaves this network
 */
gboolean
lrs_ai_setup_is_local(
	const LrsAiSetup  *setup,
	gchar            **out_reason
){
	const gchar *base_url = NULL;
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *reason = NULL;
	gboolean local;

	switch (setup->provider_type) {
	case AI_PROVIDER_OLLAMA:
	case AI_PROVIDER_OPENAI_COMPATIBLE:
	case AI_PROVIDER_OPENAI:
		base_url = ai_config_get_base_url(setup->ai_config, setup->provider_type);
		break;
	default:
		reason = g_strdup_printf("%s is a hosted service or an agent CLI",
		                         ai_provider_type_to_string(setup->provider_type));
		break;
	}
	if (reason == NULL && (base_url == NULL || base_url[0] == '\0'))
		reason = g_strdup_printf("%s has no base URL here, so it is the hosted service",
		                         ai_provider_type_to_string(setup->provider_type));
	if (reason == NULL) {
		uri = g_uri_parse(base_url, G_URI_FLAGS_NONE, NULL);
		if (uri == NULL || !host_is_local(g_uri_get_host(uri)))
			reason = g_strdup_printf("its base URL %s is not on this machine or a private network", base_url);
	}
	if (reason == NULL && setup->model != NULL &&
	    (g_str_has_suffix(setup->model, ":cloud") || g_str_has_suffix(setup->model, "-cloud")))
		reason = g_strdup_printf("the model %s is an Ollama cloud model, which runs on Ollama's service",
		                         setup->model);
	local = reason == NULL;
	if (out_reason != NULL)
		*out_reason = g_steal_pointer(&reason);
	return local;
}

/**
 * lrs_ai_setup_describe:
 * @setup: an initialised setup
 *
 * Returns: (transfer full): the provider and model for people, such as
 *   "ollama · llama3.2"
 */
gchar *
lrs_ai_setup_describe(
	const LrsAiSetup  *setup
){
	return g_strdup_printf("%s%s%s", ai_provider_type_to_string(setup->provider_type),
	                       setup->model != NULL ? " \xc2\xb7 " : "", setup->model != NULL ? setup->model : "");
}

/* ------------------------------------------------------------------------ */
/* One answer                                                               */
/* ------------------------------------------------------------------------ */

typedef struct
{
	GObject         *provider;
	GCancellable    *cancellable;   /* ours: the caller's, chained */
	gulong           chained_id;    /* the caller's cancellable -> ours */
	GCancellable    *chained;
	guint            timeout_id;
	guint            timeout_seconds;
	gulong           delta_id;
	LrsAiDeltaFunc   on_delta;
	gpointer         delta_data;
	gboolean         timed_out;
} AnswerData;

static void
answer_data_free(
	gpointer  data
){
	AnswerData *d = data;

	if (d->timeout_id != 0)
		g_source_remove(d->timeout_id);
	if (d->delta_id != 0)
		g_signal_handler_disconnect(d->provider, d->delta_id);
	if (d->chained != NULL) {
		g_cancellable_disconnect(d->chained, d->chained_id);
		g_object_unref(d->chained);
	}
	g_clear_object(&d->cancellable);
	g_clear_object(&d->provider);
	g_free(d);
}

/* AiStreamable::delta: one more piece of the answer. */
static void
answer_on_delta(
	AiStreamable  *streamable,
	const gchar   *text,
	gpointer       user_data
){
	AnswerData *d = user_data;

	(void)streamable;
	if (text != NULL && d->on_delta != NULL)
		d->on_delta(text, d->delta_data);
}

/* The answer took too long: cancel it, and say so in the error. */
static gboolean
answer_on_timeout(
	gpointer  user_data
){
	AnswerData *d = user_data;

	d->timeout_id = 0;
	d->timed_out = TRUE;
	g_cancellable_cancel(d->cancellable);
	return G_SOURCE_REMOVE;
}

/* The caller cancelled: cancel the request too. */
static void
answer_on_cancelled(
	GCancellable  *cancellable,
	gpointer       user_data
){
	AnswerData *d = user_data;

	(void)cancellable;
	g_cancellable_cancel(d->cancellable);
}

static void
answer_on_done(
	GObject       *source,
	GAsyncResult  *result,
	gpointer       user_data
){
	g_autoptr(GTask) task = user_data;
	AnswerData *d = g_task_get_task_data(task);
	g_autoptr(AiResponse) response = NULL;
	g_autoptr(GError) error = NULL;

	if (AI_IS_STREAMABLE(source))
		response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source), result, &error);
	else
		response = ai_provider_chat_finish(AI_PROVIDER(source), result, &error);
	if (response == NULL) {
		if (d->timed_out)
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_TIMEOUT, "it took longer than %u s",
			                        d->timeout_seconds);
		else
			g_task_return_error(task, g_steal_pointer(&error));
		return;
	}
	/* an answer with no text (a thinking model out of tokens) is a failure,
	 * so callers always get text or an error */
	{
		gchar *text = ai_response_get_text(response);

		if (text == NULL || text[strspn(text, " \t\r\n")] == '\0') {
			g_free(text);
			g_task_return_new_error(task, LRS_ERROR, LRS_ERROR_PARSE,
			                        "the model answered with no text (out of tokens? try a larger max_tokens)");
			return;
		}
		g_task_return_pointer(task, text, g_free);
	}
}

/**
 * lrs_ai_answer_async:
 * @provider: a provider from lrs_ai_setup_new_provider()
 * @messages: (element-type AiMessage): the conversation so far
 * @system: the system prompt
 * @max_tokens: the answer length cap
 * @timeout_seconds: how long the answer may take; 0 for no limit
 * @on_delta: (nullable) (scope notified): called with each streamed piece
 * @delta_data: (closure on_delta): data for @on_delta
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the answer
 * @user_data: data for @callback
 *
 * Asks for one answer with no tools: the model answers from @messages
 * alone. A provider that streams calls @on_delta as the answer grows; the
 * final text is what lrs_ai_answer_finish() returns either way.
 */
void
lrs_ai_answer_async(
	GObject              *provider,
	GList                *messages,
	const gchar          *system,
	gint                  max_tokens,
	guint                 timeout_seconds,
	LrsAiDeltaFunc        on_delta,
	gpointer              delta_data,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	GTask *task = g_task_new(NULL, cancellable, callback, user_data);
	AnswerData *d = g_new0(AnswerData, 1);

	g_task_set_source_tag(task, lrs_ai_answer_async);
	g_task_set_task_data(task, d, answer_data_free);
	d->provider = g_object_ref(provider);
	d->cancellable = g_cancellable_new();
	d->on_delta = on_delta;
	d->delta_data = delta_data;
	d->timeout_seconds = timeout_seconds;
	if (cancellable != NULL) {
		d->chained = g_object_ref(cancellable);
		d->chained_id = g_cancellable_connect(cancellable, G_CALLBACK(answer_on_cancelled), d, NULL);
	}
	if (timeout_seconds > 0)
		d->timeout_id = g_timeout_add_seconds(timeout_seconds, answer_on_timeout, d);

	/* no tools, ever */
	if (AI_IS_STREAMABLE(provider)) {
		d->delta_id = g_signal_connect(provider, "delta", G_CALLBACK(answer_on_delta), d);
		ai_streamable_chat_stream_async(AI_STREAMABLE(provider), messages, system, max_tokens, NULL,
		                                d->cancellable, answer_on_done, task);
	} else {
		ai_provider_chat_async(AI_PROVIDER(provider), messages, system, max_tokens, NULL,
		                       d->cancellable, answer_on_done, task);
	}
}

/**
 * lrs_ai_answer_finish:
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the answer's text, never empty;
 *   %NULL with @error set on failure, including an answer with no text
 */
gchar *
lrs_ai_answer_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ------------------------------------------------------------------------ */
/* Tidying an answer                                                        */
/* ------------------------------------------------------------------------ */

/* How a model announces what it is about to do. */
static const gchar * const narration_openers[] = {
	"i'll ", "i will ", "i'm going to ", "i am going to ", "i need to ", "i'm ", "i am ",
	"let me ", "let's ", "first, i ", "first i ", "now i ", "next, i ", "next i ",
	"okay", "ok,", "ok.", "alright", "sure", "certainly", "great,", NULL
};

/* TRUE when the paragraph [start, end) has a "[n]" citation in it. */
static gboolean
has_citation(
	const gchar  *start,
	const gchar  *end
){
	const gchar *p;

	for (p = start; p + 2 < end; p++)
		if (p[0] == '[' && g_ascii_isdigit(p[1]))
			return TRUE;
	return FALSE;
}

/* TRUE when the paragraph [start, end) is the model talking about its own
 * next steps: it opens like narration, is short, is plain prose (not a
 * heading, list or code) and cites nothing. */
static gboolean
is_narration(
	const gchar  *start,
	const gchar  *end
){
	g_autofree gchar *head = NULL;
	guint i;

	if (end - start > 400 || has_citation(start, end))
		return FALSE;
	if (*start == '#' || *start == '-' || *start == '*' || *start == '>' || *start == '`' ||
	    *start == '|' || g_ascii_isdigit(*start))
		return FALSE;
	head = g_ascii_strdown(start, MIN(end - start, 32));
	for (i = 0; narration_openers[i] != NULL; i++)
		if (g_str_has_prefix(head, narration_openers[i]))
			return TRUE;
	return FALSE;
}

/* TRUE when @line (no newline) heads a list of sources: "Sources:",
 * "**Sources**", "## References", "Citations -" and the like. */
static gboolean
is_sources_heading(
	const gchar  *line,
	gsize         len
){
	static const gchar * const words[] = { "sources", "references", "citations", "works cited", NULL };
	g_autofree gchar *low = g_ascii_strdown(line, (gssize)len);
	const gchar *p = low;
	guint i;

	while (*p == '#' || *p == '*' || *p == '_' || *p == ' ' || *p == '\t')
		p++;
	for (i = 0; words[i] != NULL; i++) {
		gsize n = strlen(words[i]);

		if (strncmp(p, words[i], n) != 0)
			continue;
		p += n;
		while (*p == '*' || *p == '_' || *p == ' ' || *p == ':' || *p == '-')
			p++;
		/* the heading alone, or the list on the same line */
		return *p == '\0' || *p == '[' || g_str_has_prefix(p, "http") || g_ascii_isdigit(*p);
	}
	return FALSE;
}

/* TRUE when @line (no newline) is an entry of a sources list: blank, a
 * URL, a "[n]" or a list item. */
static gboolean
is_sources_entry(
	const gchar  *line,
	gsize         len
){
	g_autofree gchar *copy = g_strndup(line, len);
	const gchar *p = g_strstrip(copy);

	return *p == '\0' || strstr(p, "http://") != NULL || strstr(p, "https://") != NULL ||
	       (p[0] == '[' && g_ascii_isdigit(p[1])) || g_str_has_prefix(p, "- ") ||
	       g_str_has_prefix(p, "* ") || (g_ascii_isdigit(p[0]) && strchr(p, '.') != NULL);
}

/**
 * lrs_ai_tidy_answer:
 * @text: (nullable): the model's final answer
 * @drop_sources: %TRUE to remove a list of sources at the end, for a page
 *   that shows the sources itself
 *
 * Removes what an agent CLI writes around the answer: paragraphs at the
 * start in which the model says what it is about to do ("I'll check the
 * implementation first..."), and, with @drop_sources, a closing
 * "Sources:" list that repeats the page's own sources. A narration
 * paragraph is short, cites nothing and opens with a phrase such as
 * "I'll", "Let me" or "Sure"; a closing list is a sources heading after
 * which every line is a URL, a citation or a list item. When removing
 * would leave nothing, @text comes back as it is.
 *
 * Returns: (transfer full): the tidied answer
 */
gchar *
lrs_ai_tidy_answer(
	const gchar  *text,
	gboolean      drop_sources
){
	const gchar *start;
	const gchar *end;
	const gchar *line;

	if (text == NULL)
		return g_strdup("");
	start = text;
	end = text + strlen(text);

	/* 1. leading narration, one paragraph at a time */
	for (;;) {
		const gchar *body = start;
		const gchar *stop;
		const gchar *next;

		while (g_ascii_isspace(*body))
			body++;
		stop = strstr(body, "\n\n");
		if (stop == NULL)
			break; /* a single paragraph is the answer, whatever it says */
		next = stop;
		while (g_ascii_isspace(*next))
			next++;
		if (*next == '\0' || !is_narration(body, stop))
			break;
		start = next;
	}

	/* 2. a closing sources list: find its heading, check what follows */
	if (drop_sources) {
		const gchar *heading = NULL;

		for (line = start; line < end;) {
			const gchar *nl = memchr(line, '\n', (gsize)(end - line));
			const gchar *stop = nl != NULL ? nl : end;

			if (heading == NULL || !is_sources_entry(line, (gsize)(stop - line)))
				heading = is_sources_heading(line, (gsize)(stop - line)) ? line : NULL;
			line = nl != NULL ? nl + 1 : end;
		}
		if (heading != NULL && has_citation(start, heading))
			end = heading;
	}

	while (end > start && g_ascii_isspace(end[-1]))
		end--;
	if (end == start)
		return g_strdup(text);
	return g_strndup(start, (gsize)(end - start));
}

/* ------------------------------------------------------------------------ */
/* Reading a module's settings                                              */
/* ------------------------------------------------------------------------ */

/**
 * lrs_ai_config_check_keys:
 * @config: (nullable): the module's config section
 * @section: its name, for the error ("modules.research")
 * @known: (array zero-terminated=1): the keys the module reads
 * @error: return location for a #GError
 *
 * An unknown key is a typo the operator wants to hear about.
 *
 * Returns: %TRUE if every key of @config is in @known
 */
gboolean
lrs_ai_config_check_keys(
	YamlMapping         *config,
	const gchar         *section,
	const gchar * const *known,
	GError             **error
){
	g_autoptr(GList) members = NULL;
	GList *l;

	if (config == NULL)
		return TRUE;
	members = yaml_mapping_get_members(config);
	for (l = members; l != NULL; l = l->next) {
		if (!g_strv_contains(known, l->data)) {
			g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s: unknown key '%s'", section,
			            (const gchar *)l->data);
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lrs_ai_config_read_int:
 * @config: the module's config section
 * @section: its name, for the error
 * @key: the member to read
 * @min: the smallest value accepted
 * @max: the largest value accepted
 * @out: (inout): the value; unchanged when @key is absent
 * @error: return location for a #GError
 *
 * Returns: %TRUE unless @key holds something other than an integer from
 *   @min to @max
 */
gboolean
lrs_ai_config_read_int(
	YamlMapping  *config,
	const gchar  *section,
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
		            "%s.%s must be an integer from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT,
		            section, key, min, max);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

/**
 * lrs_ai_config_read_bool:
 * @config: the module's config section
 * @section: its name, for the error
 * @key: the member to read
 * @out: (inout): the value; unchanged when @key is absent
 * @error: return location for a #GError
 *
 * Accepts true/yes/on and false/no/off, in any case.
 *
 * Returns: %TRUE unless @key holds something else
 */
gboolean
lrs_ai_config_read_bool(
	YamlMapping  *config,
	const gchar  *section,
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
	g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.%s must be true or false", section, key);
	return FALSE;
}

/**
 * lrs_ai_config_read_probability:
 * @config: the module's config section
 * @section: its name, for the error
 * @key: the member to read
 * @out: (inout): the value; unchanged when @key is absent
 * @error: return location for a #GError
 *
 * Returns: %TRUE unless @key holds something other than a number from 0
 *   to 1
 */
gboolean
lrs_ai_config_read_probability(
	YamlMapping  *config,
	const gchar  *section,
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
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s.%s must be a number from 0 to 1", section, key);
		return FALSE;
	}
	*out = value;
	return TRUE;
}

/**
 * lrs_ai_config_read_string:
 * @config: the module's config section
 * @key: the member to read
 * @out: (inout) (transfer full): the value; replaced when @key is present
 */
void
lrs_ai_config_read_string(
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
