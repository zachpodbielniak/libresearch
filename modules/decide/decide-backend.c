/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* decide-backend.c - building an ai-glib decision backend from settings */

#include "decide-backend.h"

/*
 * Every decision backend ai-glib implements (AiDecider):
 *   typesafe (alias jev)  TypeSafe Jev, hosted; needs an API key
 *   ollama                a local Ollama with a decision model (tev1)
 *   laya                  a Laya server
 * "auto" picks the way `ai decide` does: TypeSafe when TYPESAFE_API_KEY
 * is set, else Laya when LAYA_BASE_URL is set, else local Ollama.
 * Empty settings keep each backend's own defaults (jev-latest, tev1,
 * english; https://api.typesafe.ai, ai-glib's Ollama URL,
 * http://127.0.0.1:8000).
 */

/**
 * lrs_decide_backend_resolve:
 * @backend: "auto", "typesafe", "jev", "ollama" or "laya"
 *
 * Returns: (transfer none) (nullable): "typesafe", "ollama" or "laya", or
 *   %NULL for an unknown name
 */
const gchar *
lrs_decide_backend_resolve(
	const gchar  *backend
){
	const gchar *key;

	if (backend == NULL || backend[0] == '\0' || g_strcmp0(backend, "auto") == 0) {
		key = g_getenv("TYPESAFE_API_KEY");
		if (key != NULL && key[0] != '\0')
			return "typesafe";
		key = g_getenv("LAYA_BASE_URL");
		if (key != NULL && key[0] != '\0')
			return "laya";
		return "ollama";
	}
	if (g_strcmp0(backend, "typesafe") == 0 || g_strcmp0(backend, "jev") == 0)
		return "typesafe";
	if (g_strcmp0(backend, "ollama") == 0)
		return "ollama";
	if (g_strcmp0(backend, "laya") == 0)
		return "laya";
	return NULL;
}

/* "" counts as unset */
static gboolean
is_set(
	const gchar  *value
){
	return value != NULL && value[0] != '\0';
}

/**
 * lrs_decide_backend_new:
 * @backend: a backend name (see lrs_decide_backend_resolve())
 * @model: (nullable): the decision model; empty keeps the backend default
 * @base_url: (nullable): the server; empty keeps the backend default
 * @api_key: (nullable): the API key; empty uses the backend's variable
 *   (TYPESAFE_API_KEY, LAYA_API_KEY, OLLAMA_API_KEY)
 * @timeout_ms: the request deadline
 * @ai_config: ai-glib configuration (Ollama's URL and key come from it)
 * @out_label: (out) (transfer full): e.g. "typesafe / jev-latest"
 * @error: return location for an error
 *
 * Returns: (transfer full): an object implementing #AiDecider
 */
GObject *
lrs_decide_backend_new(
	const gchar  *backend,
	const gchar  *model,
	const gchar  *base_url,
	const gchar  *api_key,
	guint         timeout_ms,
	AiConfig     *ai_config,
	gchar       **out_label,
	GError      **error
){
	const gchar *kind = lrs_decide_backend_resolve(backend);
	g_autoptr(GObject) decider = NULL;
	g_autofree gchar *used_model = NULL;

	if (kind == NULL) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
		            "unknown decision backend '%s' (auto, typesafe, jev, ollama, laya)", backend);
		return NULL;
	}

	if (g_strcmp0(kind, "typesafe") == 0) {
		decider = G_OBJECT(ai_typesafe_client_new());
		if (is_set(base_url))
			g_object_set(decider, "base-url", base_url, NULL);
		if (is_set(model))
			g_object_set(decider, "model", model, NULL);
		if (is_set(api_key))
			g_object_set(decider, "api-key", api_key, NULL);
		g_object_set(decider, "timeout-ms", timeout_ms, NULL);
		/* fail at start-up, not at the first search */
		{
			g_autofree gchar *key = NULL;

			g_object_get(decider, "api-key", &key, "model", &used_model, NULL);
			if (!is_set(key)) {
				g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG,
				            "TypeSafe needs an API key: set TYPESAFE_API_KEY for the service "
				            "or api_key_file in modules.decide");
				return NULL;
			}
		}
	} else if (g_strcmp0(kind, "laya") == 0) {
		const gchar *env_url = g_getenv("LAYA_BASE_URL");
		const gchar *env_key = g_getenv("LAYA_API_KEY");

		decider = G_OBJECT(ai_laya_client_new());
		/* the Laya client does not read the environment itself */
		if (is_set(base_url) || is_set(env_url))
			g_object_set(decider, "base-url", is_set(base_url) ? base_url : env_url, NULL);
		if (is_set(api_key) || is_set(env_key))
			g_object_set(decider, "api-key", is_set(api_key) ? api_key : env_key, NULL);
		if (is_set(model))
			g_object_set(decider, "model", model, NULL);
		g_object_set(decider, "timeout-ms", timeout_ms, NULL);
		g_object_get(decider, "model", &used_model, NULL);
	} else {
		/* Ollama: the chat client also decides; URL and key from AiConfig */
		if (is_set(base_url))
			ai_config_set_base_url(ai_config, AI_PROVIDER_OLLAMA, base_url);
		if (is_set(api_key))
			ai_config_set_api_key(ai_config, AI_PROVIDER_OLLAMA, api_key);
		decider = ai_provider_factory_new(AI_PROVIDER_OLLAMA, ai_config, error);
		if (decider == NULL)
			return NULL;
		if (is_set(model))
			g_object_set(decider, "decision-model", model, NULL);
		g_object_set(decider, "decision-timeout-ms", timeout_ms, NULL);
		g_object_get(decider, "decision-model", &used_model, NULL);
	}

	if (!AI_IS_DECIDER(decider)) {
		g_set_error(error, LRS_ERROR, LRS_ERROR_CONFIG, "%s is not a decision backend in this ai-glib",
		            G_OBJECT_TYPE_NAME(decider));
		return NULL;
	}
	if (out_label != NULL)
		*out_label = g_strdup_printf("%s / %s", kind, is_set(used_model) ? used_model : "default");
	return g_steal_pointer(&decider);
}
