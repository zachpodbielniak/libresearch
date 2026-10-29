/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-render.h - safe HTML from model output, and the grounding prompt */

#ifndef LRS_AI_RENDER_H
#define LRS_AI_RENDER_H

#include <libresearch.h>

G_BEGIN_DECLS

gchar *
lrs_ai_markdown_to_html(
	const gchar  *markdown,
	GPtrArray    *sources
);

gchar *
lrs_ai_build_prompt(
	const gchar  *query,
	GPtrArray    *sources,
	GPtrArray    *excerpts
);

extern const gchar *lrs_ai_default_system_prompt;

G_END_DECLS

#endif /* LRS_AI_RENDER_H */
