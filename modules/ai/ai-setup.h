/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-setup.h - what every ai-glib module shares: config, provider, answers */

#ifndef LRS_AI_SETUP_H
#define LRS_AI_SETUP_H

#include <libresearch.h>
#include <ai-glib.h>

G_BEGIN_DECLS

/**
 * LrsAiSetup:
 * @section: the config section the module reads ("modules.ai")
 * @ai_config: ai-glib's configuration (its usual files, plus the module's
 *   ai_config file)
 * @provider_type: the resolved provider
 * @model: (nullable): the resolved model, %NULL for the provider's own
 * @allow_files: whether agent CLIs may read and write local files
 * @workdir: the agent CLIs' working directory
 *
 * The provider a module talks to, resolved once at activation by
 * lrs_ai_setup_init(). Every module that links ai-glib (ai, research)
 * holds one, so they resolve providers, apply the file policy and name
 * the model the same way.
 */
typedef struct
{
	gchar           *section;
	AiConfig        *ai_config;
	AiProviderType   provider_type;
	gchar           *model;
	gboolean         allow_files;
	gchar           *workdir;
} LrsAiSetup;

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
);

void
lrs_ai_setup_clear(
	LrsAiSetup  *setup
);

GObject *
lrs_ai_setup_new_provider(
	const LrsAiSetup  *setup,
	GError           **error
);

gboolean
lrs_ai_setup_is_local(
	const LrsAiSetup  *setup,
	gchar            **out_reason
);

gchar *
lrs_ai_setup_describe(
	const LrsAiSetup  *setup
);

/* ------------------------------------------------------------------------ */
/* One answer                                                               */
/* ------------------------------------------------------------------------ */

/**
 * LrsAiDeltaFunc:
 * @text: the next piece of the answer
 * @user_data: the data given to lrs_ai_answer_async()
 *
 * Called with each piece of a streamed answer as it arrives.
 */
typedef void (*LrsAiDeltaFunc) (const gchar *text, gpointer user_data);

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
);

gchar *
lrs_ai_answer_finish(
	GAsyncResult  *result,
	GError       **error
);

gchar *
lrs_ai_tidy_answer(
	const gchar  *text,
	gboolean      drop_sources
);

/* ------------------------------------------------------------------------ */
/* Reading a module's settings                                              */
/* ------------------------------------------------------------------------ */

gboolean
lrs_ai_config_check_keys(
	YamlMapping         *config,
	const gchar         *section,
	const gchar * const *known,
	GError             **error
);

gboolean
lrs_ai_config_read_int(
	YamlMapping  *config,
	const gchar  *section,
	const gchar  *key,
	gint64        min,
	gint64        max,
	gint64       *out,
	GError      **error
);

gboolean
lrs_ai_config_read_bool(
	YamlMapping  *config,
	const gchar  *section,
	const gchar  *key,
	gboolean     *out,
	GError      **error
);

gboolean
lrs_ai_config_read_probability(
	YamlMapping  *config,
	const gchar  *section,
	const gchar  *key,
	gdouble      *out,
	GError      **error
);

void
lrs_ai_config_read_string(
	YamlMapping  *config,
	const gchar  *key,
	gchar       **out
);

G_END_DECLS

#endif /* LRS_AI_SETUP_H */
